// An element held for the pushed payloads its changes name: it waits, but never for good, and the wait never piles up.
#include <cmath>

#include "davinci/lib/board.hpp"
#include "davinci/lib/ink.hpp"
#include "session_rig.hpp"

namespace {

// The node's end of a viewer's link: it can keep payload chunks back, as if lost, and counts the viewer's asks.
class ChunkHold : public sync::Link {
public:
    explicit ChunkHold(std::unique_ptr<sync::Link> inner) : inner_(std::move(inner)) {}
    bool send(const std::byte* p, size_t n) override {
        out_.insert(out_.end(), p, p + n);
        std::vector<std::byte> now;
        each_raw_frame(out_, [&](const std::byte* f, size_t m) {
            if (hold && Msg(uint8_t(f[4])) == Msg::BlobChunk) held_.emplace_back(f, f + m);
            else now.insert(now.end(), f, f + m);
        });
        return now.empty() || inner_->send(now.data(), now.size());
    }
    void recv(std::vector<std::byte>& into) override {
        size_t from = into.size();
        inner_->recv(into);
        in_.insert(in_.end(), into.begin() + long(from), into.end());
        each_frame(in_, [&](Msg k, Reader&) { asks += k == Msg::BlobWant; });
    }
    void release() {
        hold = false;
        for (auto& f : held_) inner_->send(f.data(), f.size());
        held_.clear();
    }
    void inject(const FrameWriter& f) { inner_->send(f.w.buf().data(), f.w.size()); }
    bool up() const override { return inner_->up(); }
    void close() override { inner_->close(); }
    void on_arrival(std::function<void()> f) override { inner_->on_arrival(std::move(f)); }
    bool hold = false;
    int asks = 0;

private:
    std::unique_ptr<sync::Link> inner_;
    std::vector<std::byte> out_, in_;
    std::vector<std::vector<std::byte>> held_;
};

Timing hold_timing(uint32_t summary_every = 2) {
    Timing t{60, 2, summary_every};
    t.pull_wait = 4;
    t.hold_limit = 40;
    return t;
}

// A drawer, and a viewer whose payload chunks the test can keep back, both holding a stroke-like element.
struct Viewed {
    Timing t;
    Rig rig{1, t};
    ChunkHold* down = nullptr;
    Id s;
    Hash128 h1;
    explicit Viewed(Timing tm = hold_timing()) : t(tm) {
        Device d;
        d.world = test_world(0, size_t(1) << 30);
        d.client = std::make_unique<Client>(*d.world, 4001, t);
        rig.ipads.push_back(std::move(d));
        connect_viewer(false);
        rig.run(6);
        h1 = outline(1);
        s = rig.ip(0).create();
        rig.ip(0).set(s, ss::Outline{h1});
        rig.ip(0).set(s, ss::Note{1, 0});
        rig.run(10);
        REQUIRE(viewer().alive(s));
        REQUIRE(viewer().payloads().get(h1));
    }
    // The viewer on a new link, its payload chunks kept back if hold.
    void connect_viewer(bool hold) {
        auto [a, b] = loop_pair();
        auto link = std::make_unique<ChunkHold>(std::move(a));
        down = link.get();
        down->hold = hold;
        rig.server->attach(std::move(link));
        client().connect(std::move(b));
    }
    World& viewer() { return rig.ip(1); }
    Client& client() { return rig.cl(1); }
    Hash128 outline(uint32_t seed) {
        std::vector<uint32_t> pts(256, seed);
        return rig.ip(0).payloads().put(pts.data(), pts.size() * 4, rig.ip(0).step_number());
    }
    Hash128 shown() { return viewer().get<ss::Outline>(s)->points; }
    float note() { return viewer().get<ss::Note>(s)->size; }
};

} // namespace

TEST_CASE("hold: a pushed payload that never arrives holds the element only until the hold limit, one change per part") {
    Viewed v;
    v.down->hold = true;
    Hash128 h2 = v.outline(2);
    v.rig.ip(0).set(v.s, ss::Outline{h2});
    v.rig.run(4);
    size_t most = 0;
    for (int k = 2; k <= 21; ++k) {
        v.rig.ip(0).set(v.s, ss::Note{float(k), 0});
        v.rig.run(1);
        most = std::max(most, v.client().held_changes());
        CHECK(v.shown() == v.h1);
        CHECK(v.note() == 1);
    }
    CHECK(most == 2);
    v.rig.run(int(v.t.hold_limit) + 10);
    CHECK(v.client().held_changes() == 0);
    CHECK(v.note() == 21);
    CHECK(v.shown() == h2);
    CHECK(!v.viewer().payloads().get(h2));
    v.down->release();
    v.rig.run(10);
    CHECK(v.viewer().payloads().get(h2));
}

TEST_CASE("hold: a held change replaced by a newer one waits only for what the newer one names, with no backstop copy to help") {
    Viewed v(hold_timing(1000));
    v.down->hold = true;
    v.rig.ip(0).set(v.s, ss::Outline{v.outline(2)});
    v.rig.run(4);
    REQUIRE(v.client().held_changes() > 0);
    v.rig.ip(0).set(v.s, ss::Outline{v.h1});
    v.rig.ip(0).set(v.s, ss::Note{5, 0});
    v.rig.run(4);
    CHECK(v.client().held_changes() == 0);
    CHECK(v.note() == 5);
    CHECK(v.shown() == v.h1);
}

TEST_CASE("hold: a live frame naming another missing payload while the element waits adds it, so that value never shows without it") {
    Viewed v;
    v.down->hold = true;
    v.rig.ip(0).set(v.s, ss::Outline{v.outline(2)});
    v.rig.run(4);
    REQUIRE(v.client().held_changes() > 0);
    ss::Outline lost{Hash128{77, 78}};
    FrameWriter f;
    f.begin(Msg::Live);
    f.w.u64(0);
    f.w.u64(v.rig.node->step_number() + 1);
    f.w.id(v.s);
    f.w.u32(0);
    f.w.u32(1);
    f.w.u32(uint32_t(v.rig.node->type<ss::Outline>()));
    pack_value(f.w, &lost, sizeof(lost), v.t.zero_run);
    f.end();
    v.down->inject(f);
    v.rig.run(1);
    v.down->release();
    for (int i = 0; i < 10; ++i) {
        v.rig.run(1);
        CHECK(v.viewer().payloads().get(v.shown()));
    }
}

TEST_CASE("hold: an element deleted while it waits stops asking for its payloads") {
    Viewed v;
    v.down->hold = true;
    v.rig.ip(0).set(v.s, ss::Outline{v.outline(2)});
    v.rig.run(20);
    REQUIRE(v.down->asks > 0);
    v.rig.ip(0).destroy(v.s);
    v.rig.run(10);
    REQUIRE(!v.viewer().alive(v.s));
    int asks = v.down->asks;
    v.rig.run(300);
    CHECK(v.down->asks == asks);
    CHECK(v.client().held_changes() == 0);
}

TEST_CASE("hold: a viewer that reconnects while an element waits ends with the node's values and payloads") {
    Viewed v;
    v.down->hold = true;
    Hash128 h2 = v.outline(2);
    v.rig.ip(0).set(v.s, ss::Outline{h2});
    v.rig.run(4);
    REQUIRE(v.client().held_changes() > 0);
    v.client().disconnect();
    v.rig.ip(0).set(v.s, ss::Note{9, 0});
    v.rig.run(4);
    v.rig.connect(1);
    v.rig.run(30);
    CHECK(v.client().held_changes() == 0);
    CHECK(v.note() == 9);
    CHECK(v.shown() == h2);
    CHECK(v.viewer().payloads().get(h2));
}

TEST_CASE("restart: a device connected when the node stopped is away once it starts again") {
    auto node = test_world(0, size_t(1) << 30);
    register_framework(*node);
    node->component<Paired>(Storage::Sparse, kTypeNoSync | kTypeNoCopy);
    Id conn = node->create();
    Paired was;
    was.device = 5;
    was.connected = 1;
    was.last_seen_step = 3;
    node->set(conn, was);
    for (int i = 0; i < 10; ++i) node->step();
    Server server(*node, 1, Timing{60, 2, 2});
    const Paired* c = node->get<Paired>(conn);
    CHECK(c->connected == 0);
    CHECK(c->last_seen_step == node->step_number());
}

TEST_CASE("restart: an unfinished stroke of an iPad that never returns after a node restart is finished once node code moves it home") {
    TempDir dir;
    Timing t{60, 2, 2};
    t.pull_wait = 4;
    uint64_t board_id = 77;
    Id s;
    {
        auto node = test_world(0, size_t(1) << 30);
        board::Library on_node(*node);
        Id root = on_node.open();
        save::Saver saver(*node, dir.path, board_id);
        Server server(*node, board_id, t);
        auto pad = test_world(0, size_t(1) << 30);
        Client c(*pad, 171, t);
        auto [a, b] = loop_pair();
        server.attach(std::move(a));
        c.connect(std::move(b));
        REQUIRE(step_until([&] { node->step(), pad->step(); }, [&] { return c.joined(); }));
        board::Library on_pad(*pad);
        on_pad.open();
        s = ink::begin(*pad, ink::Brush{}, ink::Pen{}, Placement{}, root);
        for (int i = 0; i < 150; i += 6) {
            std::vector<ink::Sample> part;
            for (int j = i; j < i + 6; ++j) part.push_back({float(j) * 3, std::sin(float(j) * 0.2f) * 20, 0.5f, float(j) * 1000.f / 240.f});
            ink::add(*pad, s, part);
            node->step(), pad->step();
        }
        for (int k = 0; k < 20; ++k) node->step(), pad->step();
        REQUIRE(node->has<ink::Unfinished>(s));
        saver.flush();
    }
    save::Loaded l = save::load(dir.path);
    REQUIRE(l.world);
    l.world->payloads().backing = save::payload_reader(dir.path);
    l.world->payloads().local = l.world->payloads().backing;
    board::Library lib(*l.world);
    lib.open();
    Server server(*l.world, board_id, t);
    REQUIRE(l.world->alive(s));
    for (int k = 0; k < 60; ++k) l.world->step();
    CHECK(l.world->has<ink::Unfinished>(s));
    REQUIRE(l.world->move(s, kNodeDevice));
    for (int k = 0; k < 40 * 60 && l.world->has<ink::Unfinished>(s); ++k) l.world->step();
    CHECK(!l.world->has<ink::Unfinished>(s));
    CHECK(authority_of(*l.world, s).device == kNodeDevice);
}

TEST_CASE("payloads: a pushed payload the node makes reaches every iPad holding the element unasked, on a new element and a changed one") {
    Timing t{60, 2, 2};
    t.pull_wait = 100000;
    Rig rig(2, t);
    Id old = rig.node->create();
    rig.node->set(old, ss::Note{1, 1});
    rig.run(6);
    REQUIRE(rig.ip(0).alive(old));
    auto made = [&](uint32_t seed) {
        std::vector<uint32_t> pts(512, seed);
        return rig.node->payloads().put(pts.data(), pts.size() * 4, rig.node->step_number());
    };
    Hash128 changed = made(1), fresh = made(2);
    rig.node->set(old, ss::Outline{changed});
    Id e = rig.node->create();
    rig.node->set(e, ss::Outline{fresh});
    rig.run(10);
    for (int i : {0, 1}) {
        CHECK(rig.ip(i).payloads().get(changed));
        CHECK(rig.ip(i).payloads().get(fresh));
    }
}

TEST_CASE("hold: once an element gave up waiting, a later copy naming the same missing payload shows at once") {
    Viewed v;
    v.down->hold = true;
    Hash128 h2 = v.outline(2);
    v.rig.ip(0).set(v.s, ss::Outline{h2});
    v.rig.run(int(v.t.hold_limit) + 20);
    REQUIRE(v.shown() == h2);
    REQUIRE(!v.viewer().payloads().get(h2));
    v.client().disconnect();
    v.rig.ip(0).set(v.s, ss::Note{7, 0});
    v.rig.run(4);
    v.connect_viewer(true);
    v.rig.run(12);
    CHECK(v.note() == 7);
    CHECK(v.client().held_changes() == 0);
}
