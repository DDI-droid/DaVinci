// One writer per element, requests and their answers, takes and moves, audiences by viewer, and what survives restarts.
#include <doctest/doctest.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <thread>

#include "davinci/payloads.hpp"
#include "davinci/save.hpp"
#include "davinci/sync_client.hpp"
#include "davinci/sync_server.hpp"
#include "davinci/tcp.hpp"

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
} // namespace rq

DV_FIELDS(rq::Ball, pos)
DV_FIELDS(rq::Note, size, color)
DV_FIELDS(rq::Pic, image)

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
}

struct Device {
    std::unique_ptr<World> world;
    std::unique_ptr<Client> client;
};

struct Rig {
    Timing timing;
    std::unique_ptr<World> node = World::create(0, size_t(1) << 30);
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
        d.world = World::create(0, size_t(1) << 30, RecordIndex::Hashed);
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

Status status_of(World& w, uint64_t req) {
    auto r = w.result(req);
    REQUIRE(r);
    return r->status;
}

size_t held_requests(World& node) {
    size_t n = 0;
    node.query<const PendingRequest>().each([&](Id, const PendingRequest&) { ++n; });
    return n;
}

} // namespace

TEST_CASE("requests: a write to another device's element changes nothing here until its owner applies it") {
    Rig rig(2);
    Id s = rig.ip(0).create();
    rig.ip(0).set(s, rq::Note{1, 1});
    rig.run(6);
    uint64_t req = rig.node->set(s, rq::Note{5, 1});
    CHECK(req != 0);
    CHECK(rig.node->get<rq::Note>(s)->size == 1);
    rig.run(8);
    CHECK(status_of(*rig.node, req) == Status::Applied);
    for (World* w : {rig.node.get(), &rig.ip(0), &rig.ip(1)}) CHECK(w->get<rq::Note>(s)->size == 5);

    rig.ip(1).write<rq::Note>(s)->size = 7;
    uint64_t by_write = rig.ip(1).last_request();
    CHECK(rig.ip(1).get<rq::Note>(s)->size == 5);
    rig.run(8);
    CHECK(status_of(rig.ip(1), by_write) == Status::Applied);
    CHECK(rig.ip(0).get<rq::Note>(s)->size == 7);

    rig.cl(0).request_policy = [](World&, const RequestView&) { return false; };
    uint64_t refused = rig.ip(1).set(s, rq::Note{9, 1});
    rig.run(10);
    CHECK(status_of(rig.ip(1), refused) == Status::Refused);
    for (World* w : {rig.node.get(), &rig.ip(0), &rig.ip(1)}) CHECK(w->get<rq::Note>(s)->size == 7);
}

TEST_CASE("requests: a query that writes another device's element publishes nothing, and state sync restores the copy") {
    Rig rig(1);
    std::string reported;
    rig.ip(0).on_error = [&](const std::string& m) { reported = m; };
    Id ball = rig.node->create();
    rig.node->set(ball, rq::Ball{{0, 0}});
    rig.run(6);
    rig.ip(0).query<rq::Ball>().each([](Id, rq::Ball& b) { b.pos.x = 50; });
    rig.run(30);
    CHECK(!reported.empty());
    CHECK(rig.node->get<rq::Ball>(ball)->pos.x == 0);
    CHECK(rig.ip(0).get<rq::Ball>(ball)->pos.x == 0);
}

TEST_CASE("requests: an answer reaches a requester that was away; a request for a deleted element is gone") {
    Rig rig(2);
    Id s = rig.ip(0).create();
    rig.ip(0).set(s, rq::Note{1, 1});
    rig.run(6);
    rig.cl(0).disconnect();
    rig.run(2);
    uint64_t req = rig.ip(1).set(s, rq::Note{3, 1});
    rig.run(4);
    CHECK(held_requests(*rig.node) == 1);
    rig.cl(1).disconnect();
    rig.run(2);
    rig.connect(0);
    rig.run(8);
    CHECK(rig.ip(0).get<rq::Note>(s)->size == 3);
    CHECK(!rig.ip(1).result(req));
    rig.connect(1);
    rig.run(8);
    CHECK(status_of(rig.ip(1), req) == Status::Applied);
    CHECK(held_requests(*rig.node) == 0);

    rig.ip(0).destroy(s);
    rig.ip(0).step();
    uint64_t late = rig.ip(1).set(s, rq::Note{4, 1});
    rig.ip(1).step();
    rig.run(8);
    CHECK(status_of(rig.ip(1), late) == Status::Gone);
}

TEST_CASE("requests: Sets waiting for an offline owner merge, and every merged request gets the answer") {
    Rig rig(1);
    Id s = rig.ip(0).create();
    rig.ip(0).set(s, rq::Note{1, 1});
    rig.run(6);
    rig.cl(0).disconnect();
    rig.run(2);
    uint64_t a = rig.node->set(s, rq::Note{2, 1});
    rig.run(1);
    uint64_t b = rig.node->set(s, rq::Note{3, 1});
    rig.run(2);
    CHECK(held_requests(*rig.node) == 1);
    rig.connect(0);
    rig.run(8);
    CHECK(rig.ip(0).get<rq::Note>(s)->size == 3);
    CHECK(status_of(*rig.node, a) == Status::Applied);
    CHECK(status_of(*rig.node, b) == Status::Applied);
}

TEST_CASE("requests: requests the node holds survive a node restart") {
    TempDir dir;
    Timing timing{60, 2, 2};
    auto node = World::create(0, size_t(1) << 30);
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
        pads[size_t(i)].world = World::create(0, size_t(1) << 30, RecordIndex::Hashed);
        pads[size_t(i)].client = std::make_unique<Client>(*pads[size_t(i)].world, 500 + uint64_t(i), timing);
        connect(i);
    }
    run(6);
    Id s = pads[0].world->create();
    pads[0].world->set(s, rq::Note{1, 1});
    run(6);
    pads[0].client->disconnect();
    run(2);
    uint64_t req = pads[1].world->set(s, rq::Note{6, 1});
    run(4);
    REQUIRE(held_requests(*node) == 1);

    saver->flush();
    saver.reset();
    server.reset();
    node.reset();
    save::Loaded l = save::load(dir.path, size_t(1) << 30);
    REQUIRE(l.world);
    node = std::move(l.world);
    node->payloads().backing = [&](Hash128 h, std::vector<std::byte>& out) { return save::load_payload(dir.path, h, out); };
    server = std::make_unique<Server>(*node, 9, timing);
    saver = std::make_unique<save::Saver>(*node, dir.path, 9);
    CHECK(held_requests(*node) == 1);
    connect(0);
    connect(1);
    run(12);
    CHECK(pads[0].world->get<rq::Note>(s)->size == 6);
    CHECK(node->get<rq::Note>(s)->size == 6);
    CHECK(status_of(*pads[1].world, req) == Status::Applied);
    CHECK(held_requests(*node) == 0);
}

TEST_CASE("client: an iPad relaunched while offline sends what it did offline after it joins") {
    TempDir dir;
    Rig rig(0);
    std::string world_dir = dir.path + "/world", client_dir = dir.path + "/client";
    Device d;
    d.world = World::create(0, size_t(1) << 30, RecordIndex::Hashed);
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
    save::Loaded l = save::load(world_dir, size_t(1) << 30, RecordIndex::Hashed);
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

TEST_CASE("arrival order: requests from two iPads apply in the order they arrived, not the order the iPads joined") {
    Rig rig(2);
    Id ball = rig.node->create();
    rig.node->set(ball, rq::Ball{{0, 0}});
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

TEST_CASE("write batches: a batch the node has applied is skipped when it arrives again") {
    auto node = World::create(0, size_t(1) << 30);
    Server server(*node, 1, Timing{60, 2, 2});
    node->component<rq::Note>(Storage::Table);
    auto [a, b] = loop_pair();
    server.attach(std::move(a));
    FrameWriter hello;
    hello.begin(Msg::Hello);
    hello.w.u16(kProtocol);
    hello.w.u64(55);
    hello.w.u64(0);
    hello.w.u64(0);
    hello.w.u32(0);
    hello.end();
    b->send(hello.w.buf().data(), hello.w.size());
    node->step();
    std::vector<std::byte> in;
    b->recv(in);
    uint16_t device = 0;
    each_frame(in, [&](Msg kind, Reader& r) {
        if (kind == Msg::Welcome) device = r.u16();
    });
    REQUIRE(device != 0);
    auto batch = [&](uint64_t seq, Id id) {
        FrameWriter f;
        f.begin(Msg::WriteBegin);
        f.w.u64(seq);
        f.w.u64(0);
        f.end();
        f.begin(Msg::Create);
        f.w.id(id);
        f.w.id(Id{});
        f.w.u32(0);
        f.end();
        f.begin(Msg::WriteEnd);
        f.end();
        b->send(f.w.buf().data(), f.w.size());
        node->step();
    };
    Id x(device, 1), y(device, 2);
    batch(1, x);
    CHECK(node->alive(x));
    batch(1, y);
    CHECK(!node->alive(y));
    batch(2, y);
    CHECK(node->alive(y));
}

TEST_CASE("live sync: only the listed components, rounded, and only to the listed viewers go out live") {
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
    rig.ip(0).set(pen, rq::Ball{{1.3f, 0}});
    rig.ip(0).set(pen, rq::Note{2, 1});
    rig.run(3);
    CHECK(rig.node->get<rq::Ball>(pen)->pos.x == 1.5f);
    CHECK(rig.node->get<rq::Note>(pen)->size == 1);
    CHECK(rig.ip(1).get<rq::Ball>(pen)->pos.x == 1.5f);
    CHECK(rig.ip(2).get<rq::Ball>(pen)->pos.x == 0);
}

TEST_CASE("capabilities: an iPad reports its flags when it joins") {
    Rig rig(0);
    rig.add(0x5);
    rig.run(6);
    REQUIRE(rig.cl(0).joined());
    CHECK(rig.node->get<Viewer>(rig.viewer(0))->caps == 0x5);
}

TEST_CASE("taking: the first take moves the element; a competing take asks the new owner; an owner moves its own element") {
    Rig rig(2);
    Id ball = rig.node->create();
    rig.node->set(ball, rq::Ball{{0, 0}});
    rig.run(6);
    rig.cl(0).request_policy = [](World&, const RequestView& v) { return v.op != ReqOp::TakeAuthority; };
    uint64_t first = rig.ip(0).take(ball);
    uint64_t second = rig.ip(1).take(ball);
    rig.node->step();
    rig.ip(0).step();
    rig.ip(1).step();
    rig.run(10);
    CHECK(status_of(rig.ip(0), first) == Status::Applied);
    CHECK(status_of(rig.ip(1), second) == Status::Refused);
    CHECK(rig.cl(0).owns(ball));

    rig.cl(0).request_policy = nullptr;
    uint64_t again = rig.ip(1).take(ball);
    rig.run(10);
    CHECK(status_of(rig.ip(1), again) == Status::Applied);
    CHECK(rig.cl(1).owns(ball));

    uint64_t moved = rig.ip(1).move_to(ball, rig.cl(0).device());
    rig.run(10);
    CHECK(status_of(rig.ip(1), moved) == Status::Applied);
    CHECK(rig.cl(0).owns(ball));
}

TEST_CASE("logic placement: setting where an element's logic runs moves its authority there") {
    Rig rig(1);
    Id ball = rig.node->create();
    rig.node->set(ball, rq::Ball{{0, 0}});
    rig.run(4);
    rig.node->set(ball, LogicOn{rig.cl(0).device()});
    rig.run(10);
    CHECK(rig.cl(0).owns(ball));
    CHECK(authority_of(*rig.node, ball).device == rig.cl(0).device());
}

TEST_CASE("stale writes: they become requests to the current owner, or are dropped when the board says so") {
    for (bool drop : {false, true}) {
        Rig rig(1);
        Id s = rig.ip(0).create();
        rig.ip(0).set(s, rq::Note{1, 1});
        if (drop) rig.node->set(rig.node->create(), SyncRules{1});
        rig.run(6);
        rig.cl(0).disconnect();
        rig.run(2);
        rig.ip(0).set(s, rq::Note{7, 1});
        rig.run(2);
        rig.server->take(s);
        rig.run(2);
        rig.connect(0);
        rig.run(12);
        CHECK(rig.node->get<rq::Note>(s)->size == (drop ? 1 : 7));
        CHECK(rig.ip(0).get<rq::Note>(s)->size == (drop ? 1 : 7));
    }
}

TEST_CASE("payloads: what a held request refers to stays until the request is answered") {
    Rig rig(2);
    rig.server->payload_grace = 2;
    Id s = rig.ip(0).create();
    rig.ip(0).set(s, rq::Pic{});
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

TEST_CASE("client payloads: unreferenced ones are freed; a want the node could not answer is asked again") {
    Rig rig(1);
    rig.cl(0).payload_grace = 2;
    std::vector<float> junk(64, 1.f);
    Hash128 j = rig.ip(0).payloads().put(junk.data(), junk.size() * sizeof(float));
    rig.run(30);
    CHECK(!rig.ip(0).payloads().get(j));

    rig.cl(0).payload_grace = 600;
    std::vector<float> later(64, 2.f);
    Hash128 h = content_hash(later.data(), later.size() * sizeof(float));
    rig.cl(0).want(h);
    rig.run(4);
    CHECK(!rig.ip(0).payloads().get(h));
    rig.node->payloads().put(later.data(), later.size() * sizeof(float));
    rig.run(90);
    CHECK(rig.ip(0).payloads().get(h));
}

TEST_CASE("requests over TCP: two iPads, one writes the other's element through the node") {
    auto node = World::create(0, size_t(1) << 30);
    Server server(*node, 1, Timing{60, 2, 2});
    register_types(*node);
    auto listener = TcpListener::listen(0);
    REQUIRE(listener);
    std::vector<Device> pads(2);
    for (int i = 0; i < 2; ++i) {
        pads[size_t(i)].world = World::create(0, size_t(1) << 30, RecordIndex::Hashed);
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
    pump_until([&] { return pads[1].world->alive(s); });
    REQUIRE(pads[1].world->alive(s));
    uint64_t req = pads[1].world->set(s, rq::Note{8, 1});
    pump_until([&] { return pads[1].world->result(req).has_value(); });
    CHECK(status_of(*pads[1].world, req) == Status::Applied);
    CHECK(pads[0].world->get<rq::Note>(s)->size == 8);
}
