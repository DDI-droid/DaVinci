// One writer per element, requests and their answers, takes and moves, audiences by viewer, and what survives restarts.
#include <doctest/doctest.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>
#include <thread>

#include "davinci/payloads.hpp"
#include "davinci/save.hpp"
#include "davinci/sync_client.hpp"
#include "davinci/sync_server.hpp"
#include "davinci/tcp.hpp"
#include "step_until.hpp"
#include "test_world.hpp"

using namespace dv;
using namespace dv::sync;

namespace rq {
struct Ball {
    Vec2 pos;
};
struct Note {
    float size;
    uint32_t color;
};
struct Pic {
    Hash128 image;
};
struct Gallery {
    Hash128 images[6];
};
} // namespace rq

DV_FIELDS(rq::Ball, pos)
DV_FIELDS(rq::Note, size, color)
DV_FIELDS(rq::Pic, image)
DV_FIELDS(rq::Gallery, images)

namespace {

struct TempDir {
    std::string path;
    TempDir() {
        char tmpl[] = "/tmp/dvsync-XXXXXX";
        path = mkdtemp(tmpl);
    }
    ~TempDir() { std::filesystem::remove_all(path); }
};

void register_types(World& w) {
    w.component<rq::Ball>(Storage::Table);
    w.component<rq::Note>(Storage::Table);
    w.component<rq::Pic>(Storage::Table);
    w.component<rq::Gallery>(Storage::Table);
}

struct Device {
    std::unique_ptr<World> world;
    std::unique_ptr<Client> client;
};

struct Rig {
    Timing timing;
    std::unique_ptr<World> node = test_world(0, size_t(1) << 30);
    std::unique_ptr<Server> server;
    std::vector<Device> ipads;

    explicit Rig(int n, Timing t = {60, 2, 2}) : timing(t) {
        server = std::make_unique<Server>(*node, 42, timing);
        register_types(*node);
        for (int i = 0; i < n; ++i) add();
        run(6);
    }
    void add(uint32_t caps = 0) {
        Device d;
        d.world = test_world(0, size_t(1) << 30);
        d.client = std::make_unique<Client>(*d.world, 1000 + uint64_t(ipads.size()), timing);
        d.client->capabilities = caps;
        ipads.push_back(std::move(d));
        connect(int(ipads.size()) - 1);
    }
    void connect(int i) {
        auto [a, b] = loop_pair();
        server->attach(std::move(a));
        ipads[size_t(i)].client->connect(std::move(b));
    }
    void run(int rounds) {
        for (int r = 0; r < rounds; ++r) {
            node->step();
            for (auto& d : ipads) d.world->step();
        }
    }
    World& ip(int i) { return *ipads[size_t(i)].world; }
    Client& cl(int i) { return *ipads[size_t(i)].client; }
    Id viewer(int i) { return server->viewer_of(cl(i).device()); }
};

size_t held_requests(World& node) {
    size_t n = 0;
    node.query<const PendingRequest>().each([&](Id, const PendingRequest&) { ++n; });
    return n;
}

} // namespace

TEST_CASE("writes: a routed write changes nothing on the writer until its owner applies it; one Access refuses is false and sent nowhere") {
    Rig rig(2);
    Drops node_heard(*rig.node), pad_heard(rig.ip(1));
    Id s = rig.ip(0).create();
    rig.ip(0).set(s, rq::Note{1, 1});
    rig.run(6);
    CHECK(rig.node->set(s, rq::Note{5, 1}));
    CHECK(rig.node->get<rq::Note>(s)->size == 1);
    rig.run(8);
    for (World* w : {rig.node.get(), &rig.ip(0), &rig.ip(1)}) CHECK(w->get<rq::Note>(s)->size == 5);

    CHECK(!rig.ip(1).set(s, rq::Note{9, 1}));
    rig.ip(1).write<rq::Note>(s)->size = 8;
    rig.run(8);
    for (World* w : {rig.node.get(), &rig.ip(0), &rig.ip(1)}) CHECK(w->get<rq::Note>(s)->size == 5);

    rig.ip(0).set(s, open_access({Right::Change}));
    rig.run(8);
    rig.ip(1).write<rq::Note>(s)->size = 7;
    CHECK(rig.ip(1).get<rq::Note>(s)->size == 5);
    rig.run(8);
    for (World* w : {rig.node.get(), &rig.ip(0), &rig.ip(1)}) CHECK(w->get<rq::Note>(s)->size == 7);
    CHECK(node_heard.heard.empty());
    CHECK(pad_heard.heard.empty());
}

TEST_CASE("writes: the node re-checks a routed write against Access as it is when the write arrives, and a refused one is a notice") {
    Rig rig(2);
    Drops heard(rig.ip(1));
    Id s = rig.ip(0).create();
    rig.ip(0).set(s, rq::Note{1, 1});
    rig.ip(0).set(s, open_access({Right::Change}));
    rig.run(8);
    rig.ip(0).set(s, default_access());
    CHECK(rig.ip(1).set(s, rq::Note{4, 1}));
    rig.run(10);
    for (World* w : {rig.node.get(), &rig.ip(0), &rig.ip(1)}) CHECK(w->get<rq::Note>(s)->size == 1);
    CHECK(heard.heard == std::vector<std::pair<uint64_t, Status>>{{s.v, Status::Refused}});
}

TEST_CASE("requests: a query that writes visits only elements this device owns; an element moved to it is written from then on") {
    Rig rig(1);
    Id mine = rig.node->create();
    rig.node->set(mine, rq::Ball{{0, 0}});
    Id theirs = rig.ip(0).create();
    rig.ip(0).set(theirs, rq::Ball{{0, 0}});
    rig.run(6);
    REQUIRE(rig.node->alive(theirs));
    std::vector<uint64_t> visited;
    auto push = [&] {
        visited.clear();
        rig.node->query<rq::Ball>().each([&](Id id, rq::Ball& b) {
            visited.push_back(id.v);
            b.pos.x += 1;
        });
    };
    push();
    rig.run(8);
    CHECK(visited == std::vector<uint64_t>{mine.v});
    CHECK(rig.node->get<rq::Ball>(theirs)->pos.x == 0);
    CHECK(rig.ip(0).get<rq::Ball>(theirs)->pos.x == 0);
    CHECK(rig.ip(0).get<rq::Ball>(mine)->pos.x == 1);
    size_t read = 0;
    rig.node->query<const rq::Ball>().each([&](Id, const rq::Ball&) { ++read; });
    CHECK(read == 2);

    REQUIRE(rig.node->move(theirs, kNodeDevice));
    rig.run(10);
    CHECK(rig.node->owns(theirs));
    push();
    rig.run(8);
    CHECK(visited.size() == 2);
    CHECK(rig.ip(0).get<rq::Ball>(theirs)->pos.x == 1);
}

TEST_CASE("writes: a routed write waits on the node for an owner that is away and ends there once applied; one to a deleted element is a notice") {
    Rig rig(2);
    Drops heard(rig.ip(1));
    Id s = rig.ip(0).create();
    rig.ip(0).set(s, rq::Note{1, 1});
    rig.ip(0).set(s, open_access({Right::Change}));
    rig.run(6);
    rig.cl(0).disconnect();
    rig.run(2);
    CHECK(rig.ip(1).set(s, rq::Note{3, 1}));
    rig.run(4);
    CHECK(held_requests(*rig.node) == 1);
    rig.cl(1).disconnect();
    rig.run(2);
    rig.connect(0);
    rig.run(8);
    CHECK(rig.ip(0).get<rq::Note>(s)->size == 3);
    rig.connect(1);
    rig.run(8);
    CHECK(rig.ip(1).get<rq::Note>(s)->size == 3);
    CHECK(held_requests(*rig.node) == 0);
    CHECK(heard.heard.empty());

    rig.ip(0).destroy(s);
    rig.ip(0).step();
    CHECK(rig.ip(1).set(s, rq::Note{4, 1}));
    rig.ip(1).step();
    rig.run(8);
    CHECK(heard.heard == std::vector<std::pair<uint64_t, Status>>{{s.v, Status::Gone}});
}

TEST_CASE("writes: deleting, adding a child and reparenting follow Access's remove and add-child rights") {
    Rig rig(2);
    Id a = rig.ip(0).create();
    rig.ip(0).set(a, rq::Note{1, 1});
    Id mine = rig.ip(1).create();
    rig.ip(1).set(mine, rq::Note{2, 2});
    rig.run(8);
    CHECK(rig.ip(1).set_parent(mine, a));
    Id kid = rig.ip(1).create(a);
    CHECK(bool(kid));
    CHECK(!rig.ip(1).destroy(a));
    rig.run(8);
    CHECK(rig.node->parent(mine) == a);
    CHECK(rig.node->alive(kid));
    CHECK(rig.ip(0).alive(a));

    rig.ip(0).set(a, Access{});
    rig.run(8);
    CHECK(!rig.ip(1).create(a));
    CHECK(rig.ip(1).set_parent(mine, Id{}));
    CHECK(!rig.ip(1).set_parent(mine, a));
    rig.run(8);
    CHECK(!rig.node->parent(mine));

    rig.ip(0).set(a, open_access({Right::Remove}));
    rig.run(8);
    CHECK(rig.ip(1).destroy(a));
    CHECK(rig.ip(1).alive(a));
    rig.run(8);
    for (World* w : {rig.node.get(), &rig.ip(0), &rig.ip(1)}) CHECK(!w->alive(a));
}

TEST_CASE("writes: Sets waiting for an offline owner merge to the latest value") {
    Rig rig(1);
    Drops heard(*rig.node);
    Id s = rig.ip(0).create();
    rig.ip(0).set(s, rq::Note{1, 1});
    rig.run(6);
    rig.cl(0).disconnect();
    rig.run(2);
    rig.node->set(s, rq::Note{2, 1});
    rig.run(1);
    rig.node->set(s, rq::Note{3, 1});
    rig.run(2);
    CHECK(held_requests(*rig.node) == 1);
    rig.connect(0);
    rig.run(8);
    CHECK(rig.ip(0).get<rq::Note>(s)->size == 3);
    CHECK(held_requests(*rig.node) == 0);
    CHECK(heard.heard.empty());
}

TEST_CASE("requests: requests the node holds survive a node restart") {
    TempDir dir;
    Timing timing{60, 2, 2};
    auto node = test_world(0, size_t(1) << 30);
    auto server = std::make_unique<Server>(*node, 9, timing);
    register_types(*node);
    auto saver = std::make_unique<save::Saver>(*node, dir.path, 9);
    std::vector<Device> pads(2);
    auto connect = [&](int i) {
        auto [a, b] = loop_pair();
        server->attach(std::move(a));
        pads[size_t(i)].client->connect(std::move(b));
    };
    auto run = [&](int n) {
        for (int r = 0; r < n; ++r) {
            node->step();
            for (auto& d : pads) d.world->step();
        }
    };
    for (int i = 0; i < 2; ++i) {
        pads[size_t(i)].world = test_world(0, size_t(1) << 30);
        pads[size_t(i)].client = std::make_unique<Client>(*pads[size_t(i)].world, 500 + uint64_t(i), timing);
        connect(i);
    }
    auto both_joined = [&] { return pads[0].client->joined() && pads[1].client->joined(); };
    REQUIRE(step_until([&] { run(1); }, both_joined));
    Drops heard(*pads[1].world);
    Id s = pads[0].world->create();
    pads[0].world->set(s, rq::Note{1, 1});
    pads[0].world->set(s, open_access({Right::Change}));
    run(6);
    pads[0].client->disconnect();
    run(2);
    CHECK(pads[1].world->set(s, rq::Note{6, 1}));
    run(4);
    REQUIRE(held_requests(*node) == 1);

    saver->flush();
    saver.reset();
    server.reset();
    node.reset();
    save::Loaded l = save::load(dir.path, size_t(1) << 30);
    REQUIRE(l.world);
    node = std::move(l.world);
    node->payloads().backing = save::payload_reader(dir.path);
    server = std::make_unique<Server>(*node, 9, timing);
    saver = std::make_unique<save::Saver>(*node, dir.path, 9);
    CHECK(held_requests(*node) == 1);
    connect(0);
    connect(1);
    REQUIRE(step_until([&] { run(1); }, both_joined));
    run(12);
    CHECK(pads[0].world->get<rq::Note>(s)->size == 6);
    CHECK(node->get<rq::Note>(s)->size == 6);
    CHECK(heard.heard.empty());
    CHECK(held_requests(*node) == 0);
}

TEST_CASE("client: an iPad relaunched while offline sends what it did offline after it joins") {
    TempDir dir;
    Rig rig(0);
    std::string world_dir = dir.path + "/world", client_dir = dir.path + "/client";
    Device d;
    d.world = test_world(0, size_t(1) << 30);
    d.client = std::make_unique<Client>(*d.world, 77, rig.timing, client_dir);
    rig.ipads.push_back(std::move(d));
    rig.connect(0);
    rig.run(6);
    REQUIRE(rig.cl(0).joined());
    auto saver = std::make_unique<save::Saver>(rig.ip(0), world_dir, 1);
    rig.cl(0).disconnect();
    rig.run(2);
    Id offline = rig.ip(0).create();
    rig.ip(0).set(offline, rq::Note{4, 4});
    rig.run(3);
    CHECK(!rig.node->alive(offline));

    saver->flush();
    saver.reset();
    rig.ipads[0].client.reset();
    rig.ipads[0].world.reset();
    save::Loaded l = save::load(world_dir, size_t(1) << 30);
    REQUIRE(l.world);
    rig.ipads[0].world = std::move(l.world);
    rig.ipads[0].client = std::make_unique<Client>(rig.ip(0), 77, rig.timing, client_dir);
    REQUIRE(rig.ip(0).alive(offline));
    rig.connect(0);
    rig.run(10);
    REQUIRE(rig.node->alive(offline));
    CHECK(rig.node->get<rq::Note>(offline)->size == 4);
    CHECK(offline.device() == rig.cl(0).device());
}

TEST_CASE("audiences: keyed by viewer id; hiding never deletes what the viewer owns, and keeps its parent's placement") {
    Rig rig(2);
    Id group = rig.node->create();
    Placement at;
    at.pos = Vec3d{10, 0, 0};
    rig.node->set(group, at);
    rig.node->set(group, rq::Note{2, 2});
    rig.run(4);
    Id mine = rig.ip(0).create(group);
    rig.ip(0).set(mine, rq::Note{1, 1});
    rig.run(6);
    REQUIRE(rig.ip(1).alive(mine));

    Id v0 = rig.viewer(0);
    set_audience(*rig.node, group, AudienceMode::Except, std::span<const Id>(&v0, 1));
    rig.run(6);
    CHECK(rig.ip(0).alive(mine));
    CHECK(rig.ip(0).parent(mine) == group);
    CHECK(rig.ip(0).has<Placement>(group));
    CHECK(!rig.ip(0).has<rq::Note>(group));
    CHECK(rig.node->alive(mine));
    CHECK(rig.ip(1).alive(mine));
    CHECK(rig.ip(1).has<rq::Note>(group));

    at.pos = Vec3d{20, 0, 0};
    rig.node->set(group, at);
    rig.run(6);
    CHECK(rig.ip(0).get<Placement>(group)->pos.x == 20);

    Id only = rig.node->create();
    rig.node->set(only, rq::Ball{{1, 1}});
    Id v1 = rig.viewer(1);
    set_audience(*rig.node, only, AudienceMode::Only, std::span<const Id>(&v1, 1));
    rig.run(6);
    CHECK(!rig.ip(0).alive(only));
    CHECK(rig.ip(1).alive(only));
}

TEST_CASE("arrival order: routed writes from two iPads apply in the order they arrived, not the order the iPads joined") {
    Rig rig(2);
    Id ball = rig.node->create();
    rig.node->set(ball, rq::Ball{{0, 0}});
    rig.node->set(ball, open_access({Right::Change}));
    rig.run(6);
    rig.ip(1).set(ball, rq::Ball{{1, 0}});
    rig.ip(0).set(ball, rq::Ball{{2, 0}});
    rig.node->step();
    rig.ip(1).step();
    rig.ip(0).step();
    rig.run(6);
    CHECK(rig.node->get<rq::Ball>(ball)->pos.x == 2);
    rig.ip(0).set(ball, rq::Ball{{3, 0}});
    rig.ip(1).set(ball, rq::Ball{{4, 0}});
    rig.node->step();
    rig.ip(0).step();
    rig.ip(1).step();
    rig.run(6);
    CHECK(rig.node->get<rq::Ball>(ball)->pos.x == 4);
}

TEST_CASE("live sync: between exact sends, listed components go out rounded with the rest of their step, only to listed viewers") {
    Rig rig(3, Timing{60, 1000, 1000});
    Id pen = rig.ip(0).create();
    rig.ip(0).set(pen, rq::Ball{{0, 0}});
    rig.ip(0).set(pen, rq::Note{1, 1});
    Id v1 = rig.viewer(1);
    TypeId ball = rig.ip(0).type<rq::Ball>();
    live_sync(rig.ip(0), pen, 60, 0.5f, std::span<const TypeId>(&ball, 1), AudienceMode::Only, std::span<const Id>(&v1, 1));
    rig.run(4);
    REQUIRE(rig.ip(1).alive(pen));
    REQUIRE(rig.ip(2).alive(pen));
    rig.ip(0).set(pen, rq::Ball{{0.2f, 0}});
    rig.run(3);
    CHECK(rig.node->get<rq::Ball>(pen)->pos.x == 0.2f);
    CHECK(rig.ip(2).get<rq::Ball>(pen)->pos.x == 0.2f);

    rig.ip(0).set(pen, rq::Ball{{1.3f, 0}});
    rig.ip(0).set(pen, rq::Note{2, 1});
    rig.run(3);
    CHECK(rig.node->get<rq::Ball>(pen)->pos.x == 1.5f);
    CHECK(rig.node->get<rq::Note>(pen)->size == 2);
    CHECK(rig.ip(1).get<rq::Ball>(pen)->pos.x == 1.5f);
    CHECK(rig.ip(1).get<rq::Note>(pen)->size == 2);
    CHECK(rig.ip(2).get<rq::Ball>(pen)->pos.x == 0.2f);

    rig.ip(0).set(pen, rq::Note{3, 1});
    rig.run(3);
    CHECK(rig.node->get<rq::Note>(pen)->size == 2);
}

TEST_CASE("capabilities: an iPad reports its flags when it joins") {
    Rig rig(0);
    rig.add(0x5);
    rig.run(6);
    REQUIRE(rig.cl(0).joined());
    CHECK(rig.node->get<Viewer>(rig.viewer(0))->caps == 0x5);
}

TEST_CASE("moves: only node code moves an element, never an iPad; a move between iPads keeps the old owner's last writes; a move of "
          "an element already moving waits for it") {
    Rig rig(2);
    Drops heard(rig.ip(0)), node_heard(*rig.node);
    Id e = rig.ip(0).create();
    rig.ip(0).set(e, rq::Note{1, 1});
    rig.run(6);
    CHECK(!rig.ip(1).move(e, rig.cl(1).device()));
    CHECK(!rig.ip(0).move(e, rig.cl(1).device()));
    int missed = 0;
    rig.node->on<HandoverMissed>([&](World&, Id, const HandoverMissed&) { ++missed; });
    rig.ip(0).set(e, rq::Note{2, 1});
    REQUIRE(rig.node->move(e, rig.cl(1).device()));
    std::string trace;
    for (int i = 0; i < 10; ++i) {
        rig.run(1);
        trace += "step " + std::to_string(i) + ": node " + std::to_string(rig.node->get<rq::Note>(e)->size) + " owner " +
                 std::to_string(authority_of(*rig.node, e).device) + " | pad0 " + std::to_string(rig.ip(0).get<rq::Note>(e)->size) +
                 " owner " + std::to_string(authority_of(rig.ip(0), e).device) + " | pad1 " +
                 std::to_string(rig.ip(1).get<rq::Note>(e)->size) + " owner " + std::to_string(authority_of(rig.ip(1), e).device) + "\n";
    }
    INFO(trace);
    CHECK(missed == 0);
    CHECK(rig.cl(1).owns(e));
    CHECK(!rig.cl(0).owns(e));
    CHECK(authority_of(*rig.node, e).number == 1);
    for (World* w : {rig.node.get(), &rig.ip(0), &rig.ip(1)}) CHECK(w->get<rq::Note>(e)->size == 2);
    rig.ip(1).set(e, rq::Note{3, 1});
    rig.run(8);
    CHECK(rig.ip(0).get<rq::Note>(e)->size == 3);

    rig.ip(1).set(e, open_access({Right::Move}));
    rig.run(8);
    CHECK(!rig.ip(0).move(e, kNodeDevice));
    REQUIRE(rig.node->move(e, kNodeDevice));
    rig.run(10);
    CHECK(rig.node->owns(e));
    CHECK(rig.ip(0).get<rq::Note>(e)->size == 3);

    rig.node->set(e, default_access());
    REQUIRE(rig.node->move(e, rig.cl(0).device()));
    rig.run(6);
    REQUIRE(rig.cl(0).owns(e));
    REQUIRE(rig.node->move(e, rig.cl(1).device()));
    REQUIRE(rig.node->move(e, kNodeDevice));
    rig.run(14);
    CHECK(rig.node->owns(e));
    CHECK(authority_of(*rig.node, e).number == 5);
    CHECK(heard.heard.empty());
    CHECK(node_heard.heard.empty());
}

TEST_CASE("moves: several elements move in one handoff, all or none; one gone during the handoff moves none and is a notice") {
    Rig rig(2);
    Drops heard(*rig.node);
    Id a = rig.ip(0).create(), b = rig.ip(1).create(), c = rig.node->create();
    rig.ip(0).set(a, rq::Note{1, 1});
    rig.ip(1).set(b, rq::Note{2, 1});
    rig.node->set(c, rq::Note{3, 1});
    rig.run(6);
    std::vector<Id> group{a, b, c};
    REQUIRE(rig.node->move(group, rig.cl(1).device()));
    rig.run(10);
    for (Id id : group) {
        CHECK(rig.cl(1).owns(id));
        CHECK(authority_of(*rig.node, id).device == rig.cl(1).device());
    }
    CHECK(heard.heard.empty());

    Id d = rig.node->create();
    rig.node->set(d, rq::Note{4, 1});
    rig.run(4);
    std::vector<Id> again{a, b, d};
    REQUIRE(rig.node->move(again, rig.cl(0).device()));
    // The old owner of a and b hears nothing yet, so the handoff is still open when d goes.
    rig.node->step();
    rig.node->step();
    rig.node->destroy(d);
    rig.node->step();
    rig.node->step();
    rig.run(10);
    CHECK(rig.cl(1).owns(a));
    CHECK(rig.cl(1).owns(b));
    CHECK(authority_of(*rig.node, a).device == rig.cl(1).device());
    CHECK(heard.heard == std::vector<std::pair<uint64_t, Status>>{{a.v, Status::Gone}});
}

TEST_CASE("moves: a move unfinished at its deadline completes from the node's copy, though the old owner stays connected") {
    Rig rig(1);
    Id e = rig.ip(0).create();
    rig.ip(0).set(e, rq::Note{4, 1});
    rig.run(6);
    int warned = 0;
    rig.node->on<HandoverMissed>([&](World&, Id id, const HandoverMissed&) { warned += id == e; });
    REQUIRE(rig.node->move(e, kNodeDevice, Handover::LastChanges, 0.1f));
    rig.node->step();
    rig.node->step();
    CHECK(!rig.node->owns(e));
    for (int i = 0; i < 10; ++i) rig.node->step();
    CHECK(rig.node->owns(e));
    CHECK(rig.node->get<rq::Note>(e)->size == 4);
    CHECK(warned == 1);
    rig.run(8);
    CHECK(!rig.cl(0).owns(e));
    CHECK(rig.ip(0).get<rq::Note>(e)->size == 4);
    CHECK(authority_of(rig.ip(0), e).number == 1);
}

TEST_CASE("moves: Handover::Now switches at once, without waiting out the deadline for the old owner, and warns of nothing") {
    Rig rig(1);
    Id e = rig.ip(0).create();
    rig.ip(0).set(e, rq::Note{4, 1});
    rig.run(6);
    int warned = 0;
    rig.node->on<HandoverMissed>([&](World&, Id, const HandoverMissed&) { ++warned; });
    REQUIRE(rig.node->move(e, kNodeDevice, Handover::Now));
    for (int i = 0; i < 12; ++i) rig.node->step();
    CHECK(rig.node->owns(e));
    CHECK(rig.node->get<rq::Note>(e)->size == 4);
    CHECK(warned == 0);
}

TEST_CASE("moves: a move whose old owner hands over in time completes without a warning") {
    Rig rig(1);
    Id e = rig.ip(0).create();
    rig.ip(0).set(e, rq::Note{4, 1});
    rig.run(6);
    int warned = 0;
    rig.node->on<HandoverMissed>([&](World&, Id, const HandoverMissed&) { ++warned; });
    REQUIRE(rig.node->move(e, kNodeDevice));
    rig.run(12);
    CHECK(rig.node->owns(e));
    CHECK(warned == 0);
}

TEST_CASE("stale writes: re-checked against Access and applied by the new owner if allowed, else dropped with a notice; live values dropped") {
    enum Case { Closed, Open, Live };
    for (Case c : {Closed, Open, Live}) {
        CAPTURE(int(c));
        Rig rig(1);
        Drops heard(rig.ip(0));
        Id s = rig.ip(0).create();
        rig.ip(0).set(s, rq::Note{1, 1});
        if (c != Closed) rig.ip(0).set(s, open_access({Right::Change}));
        TypeId note = rig.ip(0).type<rq::Note>();
        if (c == Live) live_sync(rig.ip(0), s, 60, 0, std::span<const TypeId>(&note, 1));
        rig.run(6);
        rig.cl(0).disconnect();
        rig.run(2);
        rig.ip(0).set(s, rq::Note{7, 1});
        rig.run(2);
        REQUIRE(rig.node->move(s, kNodeDevice));
        rig.run(2);
        rig.connect(0);
        rig.run(12);
        uint32_t want = c == Open ? 7 : 1;
        CHECK(rig.node->get<rq::Note>(s)->size == want);
        CHECK(rig.ip(0).get<rq::Note>(s)->size == want);
        CHECK(heard.heard.size() == (c == Closed ? 1u : 0u));
    }
}

TEST_CASE("payloads: what a routed write waiting on the node refers to stays until its owner applies it") {
    Timing t{60, 2, 2};
    t.payload_grace = 2;
    Rig rig(2, t);
    Id s = rig.ip(0).create();
    rig.ip(0).set(s, rq::Pic{});
    rig.ip(0).set(s, open_access({Right::Change}));
    rig.run(6);
    rig.cl(0).disconnect();
    rig.run(2);
    std::vector<float> pixels(512, 0.25f);
    Hash128 h = rig.ip(1).payloads().put(pixels.data(), pixels.size() * sizeof(float));
    rig.ip(1).set(s, rq::Pic{h});
    rig.run(40);
    CHECK(rig.node->payloads().get(h));
    rig.connect(0);
    rig.run(10);
    CHECK(rig.ip(0).get<rq::Pic>(s)->image == h);
    CHECK(rig.node->payloads().get(h));
}

TEST_CASE("client payloads: unreferenced ones are freed") {
    Timing t{60, 2, 2};
    t.payload_grace = 2;
    Rig rig(1, t);
    std::vector<float> junk(64, 1.f);
    Hash128 j = rig.ip(0).payloads().put(junk.data(), junk.size() * sizeof(float));
    rig.run(30);
    CHECK(!rig.ip(0).payloads().get(j));
}

TEST_CASE("client payloads: a want the node could not answer is asked again while an element here names it") {
    Rig rig(1);
    std::vector<float> later(64, 2.f);
    Hash128 h = content_hash(later.data(), later.size() * sizeof(float));
    Id e = rig.node->create();
    rig.node->set(e, rq::Pic{h});
    rig.run(4);
    REQUIRE(rig.ip(0).alive(e));
    rig.cl(0).want(h);
    rig.run(4);
    CHECK(!rig.ip(0).payloads().get(h));
    rig.node->payloads().put(later.data(), later.size() * sizeof(float));
    rig.run(90);
    CHECK(rig.ip(0).payloads().get(h));
}

TEST_CASE("client payloads: a want ends once nothing here names its payload") {
    Rig rig(1);
    std::vector<float> later(64, 2.f);
    Hash128 h = content_hash(later.data(), later.size() * sizeof(float));
    Id e = rig.node->create();
    rig.node->set(e, rq::Pic{h});
    rig.run(4);
    rig.cl(0).want(h);
    rig.run(4);
    rig.node->destroy(e);
    rig.run(60);
    REQUIRE(!rig.ip(0).alive(e));
    rig.node->payloads().put(later.data(), later.size() * sizeof(float));
    rig.run(200);
    CHECK(!rig.ip(0).payloads().get(h));
}

TEST_CASE("writes over TCP: two iPads, one writes the other's element through the node") {
    auto node = test_world(0, size_t(1) << 30);
    Server server(*node, 1, Timing{60, 2, 2});
    register_types(*node);
    auto listener = TcpListener::listen(0);
    REQUIRE(listener);
    std::vector<Device> pads(2);
    for (int i = 0; i < 2; ++i) {
        pads[size_t(i)].world = test_world(0, size_t(1) << 30);
        pads[size_t(i)].client = std::make_unique<Client>(*pads[size_t(i)].world, 900 + uint64_t(i), Timing{60, 2, 2});
        auto link = tcp_connect("127.0.0.1", listener->port());
        REQUIRE(link);
        pads[size_t(i)].client->connect(std::move(link));
    }
    auto pump_until = [&](auto done) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!done() && std::chrono::steady_clock::now() < deadline) {
            while (auto l = listener->accept()) server.attach(std::move(l));
            node->step();
            for (auto& d : pads) d.world->step();
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    };
    pump_until([&] { return pads[0].client->joined() && pads[1].client->joined(); });
    REQUIRE(pads[1].client->joined());
    Id s = pads[0].world->create();
    pads[0].world->set(s, rq::Note{1, 1});
    pads[0].world->set(s, open_access({Right::Change}));
    pump_until([&] { return pads[1].world->has<Access>(s); });
    REQUIRE(pads[1].world->has<Access>(s));
    CHECK(pads[1].world->set(s, rq::Note{8, 1}));
    pump_until([&] { return pads[0].world->get<rq::Note>(s)->size == 8; });
    CHECK(pads[0].world->get<rq::Note>(s)->size == 8);
}

TEST_CASE("sync: values an owner changes in a step with structural changes arrive with them, not at the state tick") {
    Rig rig(2, Timing{60, 12, 4});
    Id p = rig.ip(0).create();
    rig.ip(0).set(p, rq::Note{1, 1});
    rig.run(30);
    REQUIRE(rig.ip(1).alive(p));
    Id c = rig.ip(0).create(p);
    rig.ip(0).set(c, rq::Ball{{1, 1}});
    rig.ip(0).set(p, rq::Note{2, 1});
    rig.run(2);
    REQUIRE(rig.ip(1).alive(c));
    CHECK(rig.node->get<rq::Note>(p)->size == 2);
    CHECK(rig.ip(1).get<rq::Note>(p)->size == 2);
}

TEST_CASE("moves: a move the node holds survives a node restart, and completes from the node's copy while its old owner is away") {
    TempDir dir;
    Timing timing{60, 2, 2};
    auto node = test_world(0, size_t(1) << 30);
    auto server = std::make_unique<Server>(*node, 9, timing);
    register_types(*node);
    auto saver = std::make_unique<save::Saver>(*node, dir.path, 9);
    std::vector<Device> pads(2);
    auto connect = [&](int i) {
        auto [a, b] = loop_pair();
        server->attach(std::move(a));
        pads[size_t(i)].client->connect(std::move(b));
    };
    auto run = [&](int n) {
        for (int r = 0; r < n; ++r) {
            node->step();
            for (auto& d : pads) d.world->step();
        }
    };
    for (int i = 0; i < 2; ++i) {
        pads[size_t(i)].world = test_world(0, size_t(1) << 30);
        pads[size_t(i)].client = std::make_unique<Client>(*pads[size_t(i)].world, 600 + uint64_t(i), timing);
        connect(i);
    }
    auto both_joined = [&] { return pads[0].client->joined() && pads[1].client->joined(); };
    REQUIRE(step_until([&] { run(1); }, both_joined));
    Id e = pads[0].world->create();
    pads[0].world->set(e, rq::Note{5, 1});
    run(6);
    REQUIRE(node->move(e, pads[1].client->device()));
    node->step();
    node->step();
    REQUIRE(held_requests(*node) == 1);

    saver->flush();
    saver.reset();
    server.reset();
    node.reset();
    save::Loaded l = save::load(dir.path, size_t(1) << 30);
    REQUIRE(l.world);
    node = std::move(l.world);
    node->payloads().backing = save::payload_reader(dir.path);
    server = std::make_unique<Server>(*node, 9, timing);
    saver = std::make_unique<save::Saver>(*node, dir.path, 9);
    CHECK(held_requests(*node) == 1);
    connect(0);
    connect(1);
    REQUIRE(step_until([&] { run(1); }, both_joined));
    run(12);
    CHECK(pads[1].client->owns(e));
    CHECK(!pads[0].client->owns(e));
    CHECK(node->get<rq::Note>(e)->size == 5);
    CHECK(held_requests(*node) == 0);
}

TEST_CASE("writes: a routed write waiting on the node keeps every payload its value names until it ends") {
    Timing t{60, 2, 2};
    t.payload_grace = 1;
    Rig rig(2, t);
    Id e = rig.ip(0).create();
    rig.ip(0).set(e, rq::Gallery{});
    rig.ip(0).set(e, open_access({Right::Change}));
    rig.run(6);
    rig.cl(0).disconnect();
    rig.run(2);
    rq::Gallery g;
    for (int i = 0; i < 6; ++i) {
        std::string img = "image " + std::to_string(i);
        g.images[i] = rig.ip(1).payloads().put(img.data(), img.size(), 0);
    }
    rig.ip(1).set(e, g);
    rig.run(24);
    CHECK(held_requests(*rig.node) == 1);
    for (Hash128 h : g.images) CHECK(rig.node->payloads().get(h));
    rig.connect(0);
    rig.run(12);
    CHECK(held_requests(*rig.node) == 0);
    const rq::Gallery* got = rig.ip(0).get<rq::Gallery>(e);
    REQUIRE(got);
    CHECK(std::memcmp(got->images, g.images, sizeof(g.images)) == 0);
}

TEST_CASE("save: an iPad's saver built before it joins binds NotSaved once it has joined") {
    TempDir node_dir, pad_dir;
    Timing timing{60, 2, 2};
    auto node = test_world(0, size_t(1) << 30);
    Server server(*node, 7, timing);
    register_types(*node);
    save::Saver node_saver(*node, node_dir.path, 7);
    auto pad = test_world(0, size_t(1) << 30);
    Client client(*pad, 77, timing);
    std::vector<std::string> errors;
    pad->on_error = [&](const std::string& m) { errors.push_back(m); };
    auto pad_saver = std::make_unique<save::Saver>(*pad, pad_dir.path, 7);
    auto [a, b] = loop_pair();
    server.attach(std::move(a));
    client.connect(std::move(b));
    auto run = [&](int n) {
        for (int i = 0; i < n; ++i) {
            node->step();
            pad->step();
        }
    };
    REQUIRE(step_until([&] { run(1); }, [&] { return client.joined(); }));
    Id kept = pad->create(), scratch = pad->create();
    pad->set(kept, rq::Note{1, 1});
    pad->set(scratch, rq::Note{2, 1});
    pad->add<save::NotSaved>(scratch);
    run(4);
    pad_saver.reset();
    save::Loaded l = save::load(pad_dir.path, size_t(1) << 30);
    REQUIRE(l.world);
    CHECK(l.world->alive(kept));
    CHECK(!l.world->alive(scratch));
    for (const std::string& m : errors) CHECK(m.find("NotSaved") == std::string::npos);
}

TEST_CASE("sync: an element holding an older layout hashes as its newest, so copies agree across a reshape") {
    TypeDesc v1;
    v1.name = "rq::Shape";
    v1.size = 4;
    v1.align = 4;
    v1.fields = {{"a", 0, 4, 1, Scalar::F32}};
    TypeDesc v2 = v1;
    v2.size = 8;
    v2.fields.push_back({"b", 4, 4, 1, Scalar::F32});
    auto older = test_world(0, size_t(1) << 30), newer = test_world(0, size_t(1) << 30);
    for (World* w : {older.get(), newer.get()}) {
        w->component(v1);
        w->component(v2);
    }
    Id e(5, 1);
    older->store().create_with_id(e);
    newer->store().create_with_id(e);
    float a = 3, ab[2] = {3, 0};
    older->store().add(e, 0, &a);
    newer->store().add(e, 1, ab);
    Writer s1, s2;
    CHECK(hash_element(*older, e, Id{}, s1) == hash_element(*newer, e, Id{}, s2));
}

TEST_CASE("events: an event goes to its element's owner once, in its sender's order, under the right to change the element; one to a deleted element is a notice") {
    Rig rig(2);
    Drops heard(rig.ip(1));
    Id s = rig.ip(0).create();
    rig.ip(0).set(s, rq::Note{1, 1});
    rig.run(6);
    std::vector<uint32_t> got;
    rig.ip(0).on<rq::Note>([&](World&, Id id, const rq::Note& n) {
        if (id == s) got.push_back(n.color);
    });
    CHECK(!rig.ip(1).send(s, rq::Note{0, 9}));
    rig.ip(0).set(s, open_access({Right::Change}));
    rig.run(8);
    for (uint32_t k = 2; k <= 4; ++k) CHECK(rig.ip(1).send(s, rq::Note{0, k}));
    rig.run(10);
    CHECK(rig.node->send(s, rq::Note{0, 5}));
    rig.run(10);
    CHECK(rig.ip(0).send(s, rq::Note{0, 6}));
    rig.run(2);
    CHECK(got == std::vector<uint32_t>{2, 3, 4, 5, 6});
    CHECK(rig.ip(0).get<rq::Note>(s)->size == 1);
    CHECK(heard.heard.empty());

    rig.ip(0).destroy(s);
    rig.ip(0).step();
    CHECK(rig.ip(1).send(s, rq::Note{0, 7}));
    rig.ip(1).step();
    rig.run(8);
    CHECK(heard.heard == std::vector<std::pair<uint64_t, Status>>{{s.v, Status::Gone}});
}

TEST_CASE("events: node code's event to an iPad's element reaches that iPad after it was away, once") {
    Rig rig(1);
    Id s = rig.ip(0).create();
    rig.ip(0).set(s, rq::Note{1, 1});
    rig.run(6);
    int heard = 0;
    rig.ip(0).on<rq::Note>([&](World&, Id id, const rq::Note& n) { heard += id == s && n.color == 3; });
    rig.cl(0).disconnect();
    rig.run(2);
    CHECK(rig.node->send(s, rq::Note{0, 3}));
    rig.run(4);
    rig.connect(0);
    rig.run(10);
    rig.cl(0).disconnect();
    rig.run(2);
    rig.connect(0);
    rig.run(10);
    CHECK(heard == 1);
}

TEST_CASE("events: an event is tagged with the board step its sender sent it at, also after waiting for an owner that was away") {
    Rig rig(2);
    Id s = rig.ip(0).create();
    rig.ip(0).set(s, rq::Note{1, 1});
    rig.ip(0).set(s, open_access({Right::Change}));
    Id n = rig.node->create();
    rig.node->set(n, rq::Note{1, 1});
    rig.node->set(n, open_access({Right::Change}));
    rig.run(8);
    // Per color: the step the event is tagged with, and the hearer's board step when it heard it.
    std::map<uint32_t, std::pair<uint64_t, uint64_t>> tags;
    auto listen = [&](World& w, Id, const rq::Note& note) { tags[note.color] = {w.event_step(), w.board_step()}; };
    rig.ip(0).on<rq::Note>(listen);
    rig.node->on<rq::Note>(listen);

    uint64_t from_pad = rig.ip(1).board_step();
    REQUIRE(rig.ip(1).send(s, rq::Note{0, 2}));
    REQUIRE(rig.ip(1).send(n, rq::Note{0, 3}));
    rig.run(10);
    REQUIRE(tags.count(2));
    REQUIRE(tags.count(3));
    CHECK(tags[2].first == from_pad);
    CHECK(tags[2].second >= from_pad);
    CHECK(tags[3].first == from_pad);
    CHECK(tags[3].second > from_pad);

    uint64_t own = rig.ip(0).board_step();
    REQUIRE(rig.ip(0).send(s, rq::Note{0, 4}));
    rig.ip(0).step();
    CHECK(tags[4].first == own);

    rig.cl(0).disconnect();
    rig.run(2);
    uint64_t from_node = rig.node->board_step();
    REQUIRE(rig.node->send(s, rq::Note{0, 5}));
    rig.run(4);
    rig.connect(0);
    rig.run(12);
    REQUIRE(tags.count(5));
    CHECK(tags[5].first == from_node);
    CHECK(tags[5].second > from_node);
    CHECK(rig.ip(0).event_step() == rig.ip(0).board_step());
}

TEST_CASE("writes: an owner's writes made offline that a lock refuses on return are notices, and the owner takes back the node's copy") {
    Rig rig(1);
    Drops heard(rig.ip(0));
    Id region = rig.node->create();
    rig.run(4);
    Id kept = rig.ip(0).create(region);
    rig.ip(0).set(kept, rq::Note{1, 1});
    Id spared = rig.ip(0).create(region);
    rig.ip(0).set(spared, rq::Note{2, 2});
    rig.run(8);
    REQUIRE(rig.node->alive(kept));
    REQUIRE(rig.node->alive(spared));

    rig.cl(0).disconnect();
    rig.run(2);
    Access lock = default_access();
    for (Right r : {Right::Change, Right::Remove, Right::AddChild, Right::ChangeAccess}) lock.grants[size_t(r)] = 0;
    lock.enforced = 1;
    rig.node->set(region, lock);
    rig.run(2);
    CHECK(rig.ip(0).set(kept, rq::Note{5, 1}));
    CHECK(rig.ip(0).destroy(spared));
    Id late = rig.ip(0).create(region);
    REQUIRE(late);
    rig.ip(0).set(late, rq::Note{3, 3});
    rig.ip(0).step();
    rig.connect(0);
    rig.run(20);

    CHECK(rig.node->get<rq::Note>(kept)->size == 1);
    CHECK(rig.ip(0).get<rq::Note>(kept)->size == 1);
    CHECK(rig.node->alive(spared));
    REQUIRE(rig.ip(0).alive(spared));
    CHECK(rig.ip(0).get<rq::Note>(spared)->size == 2);
    CHECK(!rig.node->alive(late));
    CHECK(!rig.ip(0).alive(late));
    std::vector<std::pair<uint64_t, Status>> want{{kept.v, Status::Refused}, {spared.v, Status::Refused}, {late.v, Status::Refused}};
    std::vector<std::pair<uint64_t, Status>> got = heard.heard;
    std::sort(want.begin(), want.end());
    std::sort(got.begin(), got.end());
    CHECK(got == want);

    CHECK(!rig.ip(0).set(kept, rq::Note{6, 1}));
    rig.run(8);
    CHECK(rig.node->get<rq::Note>(kept)->size == 1);
    CHECK(heard.heard.size() == want.size());
}
