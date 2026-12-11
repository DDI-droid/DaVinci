// One node and three iPads in one process, linked in memory: the multi-device scenarios from the design.
#include <doctest/doctest.h>

#include <chrono>
#include <thread>

#include "davinci/bulk.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/payloads.hpp"
#include "davinci/sync_client.hpp"
#include "davinci/sync_server.hpp"
#include "davinci/tcp.hpp"
#include "test_world.hpp"

using namespace dv;
using namespace dv::sync;

namespace st {
struct Stroke {
    float width;
    uint32_t color;
};
struct Ball {
    Vec2 pos;
};
struct Shape {
    Hash128 outline;
};
} // namespace st

DV_FIELDS(st::Stroke, width, color)
DV_FIELDS(st::Ball, pos)
DV_FIELDS(st::Shape, outline)
DV_DELIVERY(st::Shape, ::dv::Delivery::Pushed, outline)

namespace {

struct Device {
    std::unique_ptr<World> world;
    std::unique_ptr<Client> client;
    World& w() { return *world; }
};

struct Rig {
    std::unique_ptr<World> node = test_world(0, size_t(1) << 30);
    std::unique_ptr<Server> server;
    std::vector<Device> ipads;
    Timing timing;

    explicit Rig(int n, Timing t = {60, 2, 2}) : timing(t) {
        server = std::make_unique<Server>(*node, 42, timing);
        node->component<st::Stroke>(Storage::Table);
        node->component<st::Ball>(Storage::Table);
        node->component<st::Shape>(Storage::Table);
        for (int i = 0; i < n; ++i) add();
        run(6);
    }
    void add() {
        Device d;
        d.world = test_world(0, size_t(1) << 30);
        d.client = std::make_unique<Client>(*d.world, 1000 + uint64_t(ipads.size()), timing);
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
};

} // namespace

TEST_CASE("sync: iPads join, get device numbers, viewers, and the board") {
    Rig rig(0);
    Id early = rig.node->create();
    rig.node->set(early, st::Ball{{1, 2}});
    rig.run(1);
    Device d;
    d.world = test_world(0, size_t(1) << 30);
    d.client = std::make_unique<Client>(*d.world, 7, rig.timing);
    rig.ipads.push_back(std::move(d));
    rig.connect(0);
    rig.run(4);
    Client& c = rig.cl(0);
    REQUIRE(c.joined());
    CHECK(c.device() == 1);
    CHECK(c.owns(c.viewer()));
    REQUIRE(rig.ip(0).alive(early));
    CHECK(rig.ip(0).get<st::Ball>(early)->pos.x == 1);
    Id late = rig.node->create();
    rig.node->set(late, st::Ball{{3, 4}});
    rig.run(4);
    REQUIRE(rig.ip(0).alive(late));
    CHECK(rig.ip(0).get<st::Ball>(late)->pos.y == 4);
    CHECK(rig.server->connected() == 1);
}

TEST_CASE("sync: an iPad's own elements reach the node and the other iPads") {
    Rig rig(3);
    World& a = rig.ip(0);
    Id s = a.create();
    a.set(s, st::Stroke{2.5f, 0xff0000});
    rig.run(6);
    REQUIRE(rig.node->alive(s));
    CHECK(rig.node->get<st::Stroke>(s)->width == 2.5f);
    REQUIRE(rig.ip(1).alive(s));
    REQUIRE(rig.ip(2).alive(s));
    a.set(s, st::Stroke{4, 0xff0000});
    rig.run(6);
    CHECK(rig.node->get<st::Stroke>(s)->width == 4);
    CHECK(rig.ip(2).get<st::Stroke>(s)->width == 4);
    a.destroy(s);
    rig.run(4);
    CHECK(!rig.node->alive(s));
    CHECK(!rig.ip(1).alive(s));
}

TEST_CASE("sync: a write Access allows on another device's element goes to its owner; one it refuses is false and goes nowhere") {
    Rig rig(3);
    World& a = rig.ip(0);
    Id s = a.create();
    a.set(s, st::Stroke{1, 1});
    rig.run(6);
    CHECK(!rig.ip(1).set(s, st::Stroke{20, 1}));
    rig.run(8);
    CHECK(a.get<st::Stroke>(s)->width == 1);
    CHECK(rig.node->get<st::Stroke>(s)->width == 1);

    a.set(s, open_access({Right::Change}));
    rig.run(8);
    CHECK(rig.ip(1).set(s, st::Stroke{9, 1}));
    CHECK(rig.ip(1).get<st::Stroke>(s)->width == 1);
    rig.run(8);
    CHECK(a.get<st::Stroke>(s)->width == 9);
    CHECK(rig.node->get<st::Stroke>(s)->width == 9);
    CHECK(rig.ip(2).get<st::Stroke>(s)->width == 9);
}

TEST_CASE("sync: an iPad writes a node element Access opens to it; the node's writes to an iPad's element go to that iPad") {
    Rig rig(2);
    Id ball = rig.node->create();
    rig.node->set(ball, st::Ball{{0, 0}});
    rig.node->set(ball, open_access({Right::Change}));
    rig.run(4);
    rig.ip(0).set(ball, st::Ball{{5, 5}});
    rig.run(6);
    CHECK(rig.node->get<st::Ball>(ball)->pos.x == 5);
    CHECK(rig.ip(1).get<st::Ball>(ball)->pos.x == 5);

    Id s = rig.ip(1).create();
    rig.ip(1).set(s, st::Stroke{1, 7});
    rig.run(6);
    rig.node->set(s, st::Stroke{3, 7});
    rig.run(8);
    CHECK(rig.ip(1).get<st::Stroke>(s)->width == 3);
    CHECK(rig.ip(0).get<st::Stroke>(s)->width == 3);
}

TEST_CASE("sync: authority moves from the node and between iPads, by handshake") {
    Rig rig(2);
    Id ball = rig.node->create();
    rig.node->set(ball, st::Ball{{0, 0}});
    rig.run(4);
    REQUIRE(rig.node->move(ball, rig.cl(0).device()));
    rig.run(4);
    CHECK(rig.cl(0).owns(ball));
    CHECK(authority_of(*rig.node, ball).number == 1);
    rig.ip(0).set(ball, st::Ball{{7, 0}});
    rig.run(6);
    CHECK(rig.node->get<st::Ball>(ball)->pos.x == 7);
    CHECK(rig.ip(1).get<st::Ball>(ball)->pos.x == 7);

    REQUIRE(rig.node->move(ball, rig.cl(1).device()));
    rig.run(6);
    CHECK(rig.cl(1).owns(ball));
    CHECK(!rig.cl(0).owns(ball));
    CHECK(authority_of(*rig.node, ball).number == 2);
    rig.ip(1).set(ball, st::Ball{{8, 0}});
    rig.run(6);
    CHECK(rig.ip(0).get<st::Ball>(ball)->pos.x == 8);

    CHECK(!rig.ip(0).move(ball, rig.cl(0).device()));
    CHECK(!rig.ip(1).move(ball, rig.cl(0).device()));
    REQUIRE(rig.node->move(ball, rig.cl(0).device()));
    rig.run(8);
    CHECK(rig.cl(0).owns(ball));
    CHECK(!rig.cl(1).owns(ball));
    CHECK(authority_of(*rig.node, ball).number == 3);
}

TEST_CASE("sync: audiences hide elements from chosen viewers; overrides give one viewer its own values") {
    Rig rig(2);
    Id secret = rig.node->create();
    rig.node->set(secret, st::Ball{{1, 1}});
    Id vb = rig.server->viewer_of(rig.cl(1).device());
    set_audience(*rig.node, secret, AudienceMode::Except, std::span<const Id>(&vb, 1));
    rig.run(4);
    CHECK(rig.ip(0).alive(secret));
    CHECK(!rig.ip(1).alive(secret));
    rig.node->remove<Audience>(secret);
    rig.run(4);
    CHECK(rig.ip(1).alive(secret));

    Id va = rig.server->viewer_of(rig.cl(0).device());
    Id ov = rig.node->create();
    rig.node->set(ov, OverrideOf{secret, va});
    rig.node->set(ov, st::Ball{{100, 100}});
    rig.node->set(secret, st::Ball{{2, 2}});
    rig.run(6);
    CHECK(rig.ip(0).get<st::Ball>(secret)->pos.x == 100);
    CHECK(rig.ip(1).get<st::Ball>(secret)->pos.x == 2);
    CHECK(!rig.ip(0).alive(ov));
}

TEST_CASE("sync: state sync repairs a copy that drifted, in both directions") {
    Rig rig(2);
    Id ball = rig.node->create();
    rig.node->set(ball, st::Ball{{1, 1}});
    Id s = rig.ip(0).create();
    rig.ip(0).set(s, st::Stroke{5, 5});
    rig.run(6);
    World& b = rig.ip(1);
    st::Ball drifted{{66, 66}};
    b.store().add(ball, b.type<st::Ball>(), &drifted);
    b.collect(Author{kNodeDevice, 0});
    st::Stroke wrong{77, 5};
    rig.node->store().add(s, rig.node->type<st::Stroke>(), &wrong);
    rig.node->collect(Author{rig.cl(0).device(), 0});
    rig.run(24);
    CHECK(b.get<st::Ball>(ball)->pos.x == 1);
    CHECK(rig.node->get<st::Stroke>(s)->width == 5);
}

TEST_CASE("sync: an iPad keeps working offline and catches up on reconnect") {
    Rig rig(2);
    Id ball = rig.node->create();
    rig.node->set(ball, st::Ball{{1, 1}});
    Id s = rig.ip(0).create();
    rig.ip(0).set(s, st::Stroke{1, 1});
    rig.run(6);
    REQUIRE(rig.node->alive(s));

    rig.cl(0).disconnect();
    rig.run(2);
    Id offline = rig.ip(0).create();
    rig.ip(0).set(offline, st::Stroke{3, 3});
    rig.ip(0).set(s, st::Stroke{2, 1});
    rig.node->destroy(ball);
    rig.run(6);
    CHECK(!rig.node->alive(offline));
    CHECK(rig.ip(0).alive(ball));

    rig.connect(0);
    rig.run(10);
    CHECK(rig.node->alive(offline));
    CHECK(rig.node->get<st::Stroke>(s)->width == 2);
    CHECK(rig.ip(1).alive(offline));
    CHECK(!rig.ip(0).alive(ball));
}

TEST_CASE("sync: a payload goes along to those who cannot have it, others pull it, and it is freed when unused") {
    Timing t{60, 2, 2};
    t.payload_grace = 4;
    Rig rig(2, t);
    std::vector<float> outline(1000);
    for (size_t i = 0; i < outline.size(); ++i) outline[i] = float(i) * 0.5f;
    Hash128 h = rig.ip(0).payloads().put(outline.data(), outline.size() * sizeof(float));
    Id s = rig.ip(0).create();
    rig.ip(0).set(s, st::Shape{h});
    rig.run(6);
    REQUIRE(rig.node->payloads().get(h));
    CHECK(rig.node->payloads().refs(h) == 1);
    REQUIRE(rig.ip(1).alive(s));
    REQUIRE(rig.ip(1).payloads().get(h));

    rig.add();
    rig.run(6);
    REQUIRE(rig.ip(2).alive(s));
    CHECK(!rig.ip(2).payloads().get(h));
    rig.cl(2).want(rig.ip(2).get<st::Shape>(s)->outline);
    rig.run(4);
    REQUIRE(rig.ip(2).payloads().get(h));
    CHECK(rig.ip(2).payloads().get(h)->size() == outline.size() * sizeof(float));
    rig.ip(0).destroy(s);
    rig.run(20);
    CHECK(rig.node->payloads().refs(h) == 0);
    CHECK(!rig.node->payloads().get(h));
}

TEST_CASE("sync: bulk column writes on the node reach the iPads") {
    Rig rig(1);
    std::vector<Id> balls;
    for (int i = 0; i < 200; ++i) {
        balls.push_back(rig.node->create());
        rig.node->set(balls.back(), st::Ball{{float(i), 0}});
    }
    rig.run(8);
    REQUIRE(rig.ip(0).alive(balls[150]));
    rig.node->query<st::Ball>().each_chunk([](size_t n, const Id*, st::Ball* b) {
        bulk::add_s({&b[0].pos.y, n, sizeof(st::Ball) / sizeof(float)}, 5);
    });
    rig.run(8);
    CHECK(rig.ip(0).get<st::Ball>(balls[150])->pos.y == 5);
    CHECK(rig.ip(0).get<st::Ball>(balls[150])->pos.x == 150);
}

TEST_CASE("sync: an iPad joins over TCP") {
    auto node = test_world(0, size_t(1) << 30);
    Server server(*node, 1, Timing{60, 2, 2});
    node->component<st::Ball>(Storage::Table);
    Id ball = node->create();
    node->set(ball, st::Ball{{4, 2}});
    auto listener = TcpListener::listen(0);
    REQUIRE(listener);
    auto ipad = test_world(0, size_t(1) << 30);
    Client client(*ipad, 99, Timing{60, 2, 2});
    auto link = tcp_connect("127.0.0.1", listener->port());
    REQUIRE(link);
    client.connect(std::move(link));
    auto pump_until = [&](auto done) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!done() && std::chrono::steady_clock::now() < deadline) {
            if (auto l = listener->accept()) server.attach(std::move(l));
            node->step();
            ipad->step();
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    };
    pump_until([&] { return client.joined(); });
    REQUIRE(client.joined());
    REQUIRE(ipad->alive(ball));
    CHECK(ipad->get<st::Ball>(ball)->pos.x == 4);
    Id mine = ipad->create();
    ipad->set(mine, st::Ball{{1, 1}});
    pump_until([&] { return node->alive(mine); });
    CHECK(node->alive(mine));
}

TEST_CASE("sync: presence stays when its iPad disconnects until node code moves it home and deletes it; live sync outruns the state tick") {
    Rig rig(2);
    board::Library on_node(*rig.node), on_0(rig.ip(0)), on_1(rig.ip(1));
    on_node.open();
    on_0.open();
    on_1.open();
    rig.run(4);
    Id pen = rig.ip(0).create();
    rig.ip(0).set(pen, st::Ball{{0, 0}});
    board::presence(rig.ip(0), pen);
    rig.run(4);
    REQUIRE(rig.ip(1).alive(pen));
    rig.ip(0).set(pen, st::Ball{{3, 3}});
    rig.run(2);
    CHECK(rig.ip(1).get<st::Ball>(pen)->pos.x == 3);

    rig.cl(0).disconnect();
    rig.run(4);
    CHECK(rig.node->alive(pen));
    REQUIRE(rig.node->move(pen, kNodeDevice));
    rig.run(8);
    REQUIRE(rig.node->owns(pen));
    rig.node->destroy(pen);
    rig.run(4);
    CHECK(!rig.node->alive(pen));
    CHECK(!rig.ip(1).alive(pen));
}

TEST_CASE("sync: a relaunched iPad never hands out an id it used before") {
    Rig rig(1);
    Id last;
    for (int i = 0; i < 5; ++i) last = rig.ip(0).create();
    rig.run(4);
    rig.ip(0).destroy(last);
    rig.run(4);
    rig.ipads[0].client.reset();
    rig.ipads[0].world = test_world(0, size_t(1) << 30);
    rig.ipads[0].client = std::make_unique<Client>(*rig.ipads[0].world, 1000, rig.timing);
    rig.connect(0);
    rig.run(6);
    REQUIRE(rig.cl(0).joined());
    Id fresh = rig.ip(0).create();
    CHECK(fresh.device() == last.device());
    CHECK(fresh.counter() > last.counter());
}

TEST_CASE("sync: a reshaped type is converted by each owner, and every copy ends on the new layout") {
    Rig rig(1);
    TypeDesc v1;
    v1.name = "t::Gauge";
    v1.size = 4;
    v1.align = 4;
    v1.fields = {{"x", 0, 4, 1, Scalar::F32}};
    TypeId n1 = rig.node->component(v1);
    rig.run(4);
    World& ip = rig.ip(0);
    TypeId i1 = ip.store().find_type("t::Gauge");
    REQUIRE(i1 != kNoType);
    Id theirs = ip.create();
    float a = 3, b = 5;
    ip.store().add(theirs, i1, &a);
    Id ours = rig.node->create();
    rig.node->store().add(ours, n1, &b);
    rig.run(6);
    REQUIRE(rig.node->alive(theirs));
    REQUIRE(ip.alive(ours));
    TypeDesc v2;
    v2.name = "t::Gauge";
    v2.size = 16;
    v2.align = 8;
    v2.fields = {{"x", 0, 8, 1, Scalar::F64}, {"z", 8, 4, 1, Scalar::F32}};
    TypeId n2 = rig.node->component(v2);
    REQUIRE(n2 != n1);
    CHECK(rig.node->store().has(ours, n2));
    CHECK(rig.node->store().has(theirs, n1));
    rig.run(8);
    for (World* w : {rig.node.get(), &ip}) {
        TypeId t2 = w->store().find_type("t::Gauge"), t1 = w == &ip ? i1 : n1;
        REQUIRE(t2 != t1);
        double x = 0;
        for (Id e : {theirs, ours}) {
            REQUIRE(w->store().has(e, t2));
            CHECK(!w->store().has(e, t1));
        }
        std::memcpy(&x, w->store().get(theirs, t2), 8);
        CHECK(x == 3);
        std::memcpy(&x, w->store().get(ours, t2), 8);
        CHECK(x == 5);
    }
}
