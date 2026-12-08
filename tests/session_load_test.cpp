// The session under load: steps larger than the link holds, slow links, long transfers, crashes mid-way.
#include <chrono>
#include <random>
#include <set>
#include <thread>

#include "davinci/tcp.hpp"
#include "session_rig.hpp"

namespace {

// Holds what it is sent as unsent until drained, and notes each frame's kind.
class SlowLink : public sync::Link {
public:
    size_t pending = 0;
    std::vector<Msg> kinds;
    bool send(const std::byte* p, size_t n) override {
        std::vector<std::byte> copy(p, p + n);
        each_frame(copy, [&](Msg k, Reader&) { kinds.push_back(k); });
        pending += n;
        return true;
    }
    void recv(std::vector<std::byte>&) override {}
    bool up() const override { return true; }
    void close() override {}
    size_t unsent() const override { return pending; }
};

// A node and one iPad over a simulated wire; the iPad may have stepped on its own first.
struct Pair {
    Timing t;
    std::unique_ptr<World> node = test_world(0, size_t(1) << 30);
    std::unique_ptr<Server> server;
    std::unique_ptr<World> pad = test_world(0, size_t(1) << 30);
    std::unique_ptr<Client> client;
    std::shared_ptr<SimWire> wire = std::make_shared<SimWire>();
    explicit Pair(Timing tm, int pre_steps = 0) : t(tm) {
        server = std::make_unique<Server>(*node, 1, t);
        register_types(*node);
        client = std::make_unique<Client>(*pad, 91, t);
        for (int i = 0; i < pre_steps; ++i) pad->step();
        server->attach(std::make_unique<SimEnd>(wire, true));
        client->connect(std::make_unique<SimEnd>(wire, false));
    }
    void tick() {
        wire->tick();
        node->step();
        wire->tick();
        pad->step();
    }
    void join(size_t rate) {
        wire->rate = rate;
        for (int i = 0; i < 400 && !client->joined(); ++i) tick();
        REQUIRE(client->joined());
    }
};

Hash128 big_payload(World& w, size_t words, uint32_t seed) {
    std::vector<uint32_t> d(words);
    for (size_t i = 0; i < d.size(); ++i) d[i] = uint32_t(i * 2654435761u + seed);
    return w.payloads().put(d.data(), d.size() * 4, w.step_number());
}

} // namespace

TEST_CASE("lanes: a message larger than a step's drain goes within a few steps, though a payload transfer is under way") {
    Timing t;
    Lanes lanes;
    SlowLink link;
    lanes.transfer(Hash128{1, 2}, std::make_shared<const std::vector<std::byte>>(size_t(8) << 20), {}, 0, 0);
    int sent_at = -1;
    for (int step = 0; step < 6000 && sent_at < 0; ++step) {
        link.pending -= std::min<size_t>(link.pending, 1500);
        FrameWriter& m = lanes.lane(Lane::Messages);
        m.begin(step == 10 ? Msg::Summary : Msg::StepBegin);
        for (int g = 0; g < (step == 10 ? 256 : 2); ++g) m.w.u64(uint64_t(g));
        m.end();
        link.kinds.clear();
        lanes.flush(link, t);
        if (std::count(link.kinds.begin(), link.kinds.end(), Msg::Summary)) sent_at = step;
    }
    CHECK(sent_at >= 10);
    CHECK(sent_at < 20);
}

TEST_CASE("lanes: while a large payload crosses a slow link, a new node element still arrives within a few steps") {
    for (bool pulling : {false, true}) {
        Pair p(Timing{});
        p.join(1500);
        Hash128 h = big_payload(*p.node, 256 << 10, 1);
        Id holder = p.node->create();
        p.node->set(holder, ss::Pic{h});
        for (int i = 0; i < 20; ++i) p.tick();
        if (pulling) p.client->want(h);
        for (int i = 0; i < 60; ++i) p.tick();
        Id x = p.node->create();
        p.node->set(x, ss::Note{5, 5});
        int ticks = 0;
        for (; ticks < 3000 && !p.pad->alive(x); ++ticks) p.tick();
        CHECK(ticks < 20);
    }
}

TEST_CASE("lanes: an iPad step whose writes exceed what a link may hold unsent goes in parts, and the link stays up") {
    Timing t{60, 2, 100000};
    auto node = test_world(0, size_t(1) << 30);
    Server server(*node, 7, t);
    register_types(*node);
    auto listener = TcpListener::listen(0);
    REQUIRE(listener);
    auto pad = test_world(0, size_t(4) << 30);
    Client client(*pad, 91, t);
    client.connect(tcp_connect("127.0.0.1", listener->port()));
    auto pump = [&](auto done, int ms) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (!done() && std::chrono::steady_clock::now() < deadline) {
            if (auto l = listener->accept()) server.attach(std::move(l));
            node->step();
            pad->step();
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    };
    pump([&] { return client.joined(); }, 2000);
    REQUIRE(client.joined());
    ss::Path path;
    path.count = 1024;
    for (int i = 0; i < 1024; ++i) path.pts[i] = float(i) + 0.5f;
    Id last;
    for (int i = 0; i < 17000; ++i) {
        last = pad->create();
        pad->set(last, path);
    }
    pump([&] { return node->alive(last); }, 20000);
    CHECK(node->alive(last));
    CHECK(client.online());
}

TEST_CASE("payloads: an iPad that stepped far ahead of the board, or far behind it, still finishes a long download") {
    for (int pre : {0, 4000}) {
        Pair p(Timing{}, pre);
        p.join(64 << 10);
        Hash128 h = big_payload(*p.node, 6 << 18, 2);
        Id holder = p.node->create();
        p.node->set(holder, ss::Pic{h});
        for (int i = 0; i < 10; ++i) p.tick();
        p.client->want(h);
        int ticks = 0;
        for (; ticks < 1500 && !p.pad->payloads().get(h); ++ticks) p.tick();
        CHECK(p.pad->payloads().get(h));
        CHECK(ticks < 200);
    }
}

TEST_CASE("pacing: an iPad writing faster than its link sends only the newest of each value, which arrives soon after writes stop") {
    for (int n : {1000, 6000}) {
        Pair p(Timing{});
        p.join(3000);
        std::vector<Id> ids;
        for (int i = 0; i < n; ++i) {
            ids.push_back(p.pad->create());
            p.pad->set(ids.back(), ss::Note{0, 1});
        }
        for (int i = 0; i < 3000 && !p.node->alive(ids.back()); ++i) p.tick();
        for (int i = 0; i < 200; ++i) p.tick();
        uint64_t before = p.client->bytes_sent();
        for (int k = 1; k <= 300; ++k) {
            for (Id e : ids) p.pad->set(e, ss::Note{float(k), 1});
            p.tick();
        }
        auto done = [&] {
            for (Id e : ids)
                if (!p.node->alive(e) || p.node->get<ss::Note>(e)->size != 300) return false;
            return true;
        };
        int ticks = 0;
        for (; ticks < 5000 && !done(); ++ticks) p.tick();
        CHECK(ticks < 60);
        CHECK(p.client->bytes_sent() - before < (size_t(4) << 20));
    }
}

TEST_CASE("crash: a value the iPad's saved world holds but had not sent yet survives the crash and reaches the node") {
    TempDir dir;
    Rig rig(0, Timing{60, 12, 4});
    std::string world_dir = dir.path + "/w", storage = dir.path + "/c";
    rig.add(storage);
    rig.run(6);
    save::Config cfg;
    cfg.sync_every = 1u << 30;
    cfg.snapshot_every = 1u << 30;
    auto saver = std::make_unique<save::Saver>(rig.ip(0), world_dir, 1, cfg);
    Id e = rig.ip(0).create();
    rig.ip(0).set(e, ss::Note{1, 1});
    rig.run(40);
    REQUIRE(rig.node->get<ss::Note>(e)->size == 1);
    rig.ip(0).set(e, ss::Note{2, 1});
    rig.ip(0).step();
    rig.ip(0).set(e, ss::Note{3, 1});
    rig.ip(0).step();
    saver->flush();
    rig.cl(0).flush_storage();
    std::filesystem::copy(world_dir, dir.path + "/w0", std::filesystem::copy_options::recursive);
    std::filesystem::copy(storage, dir.path + "/c0", std::filesystem::copy_options::recursive);
    rig.cl(0).disconnect();
    saver.reset();
    rig.ipads[0].client.reset();
    rig.ipads[0].world.reset();
    for (int i = 0; i < 4; ++i) rig.node->step();
    save::Loaded l = save::load(dir.path + "/w0", size_t(1) << 30);
    REQUIRE(l.world);
    rig.ipads[0].world = std::move(l.world);
    REQUIRE(rig.ip(0).get<ss::Note>(e)->size == 3);
    rig.ipads[0].client = std::make_unique<Client>(rig.ip(0), 3000, rig.timing, dir.path + "/c0");
    auto saver2 = std::make_unique<save::Saver>(rig.ip(0), dir.path + "/w0", 1, cfg);
    rig.connect(0);
    rig.run(80);
    CHECK(rig.ip(0).get<ss::Note>(e)->size == 3);
    CHECK(rig.node->get<ss::Note>(e)->size == 3);
}

TEST_CASE("payloads: a viewer back from away gets the pushed payloads made meanwhile, and never draws a stroke without its outline") {
    Rig rig(2);
    Hash128 h1 = big_payload(rig.ip(0), 32 << 10, 1);
    Id s = rig.ip(0).create();
    rig.ip(0).set(s, ss::Outline{h1});
    rig.run(20);
    REQUIRE(rig.ip(1).alive(s));
    REQUIRE(rig.ip(1).payloads().get(h1));
    for (int away : {0, 1}) {
        Hash128 h = big_payload(rig.ip(0), 32 << 10, 10 + uint32_t(away));
        if (away) rig.cl(1).disconnect();
        rig.ip(0).set(s, ss::Outline{h});
        rig.run(10);
        REQUIRE(rig.node->payloads().get(h));
        if (away) rig.connect(1);
        int blank = 0;
        for (int i = 0; i < 60; ++i) {
            rig.run(1);
            const ss::Outline* o = rig.ip(1).get<ss::Outline>(s);
            blank += o && !rig.ip(1).payloads().get(o->points);
        }
        CHECK(blank == 0);
        const ss::Outline* o = rig.ip(1).get<ss::Outline>(s);
        CHECK((o && o->points == h));
    }
}

TEST_CASE("id sets: an id far ahead inside the id window costs one page, and under churn a set agrees with a plain one and gives its pages back") {
    IdSet s;
    Id far(3, uint64_t(1) << 35);
    s.set(far, true);
    CHECK(s.pages() == 1);
    CHECK(s.has(far));
    CHECK(!s.has(Id(3, 1)));
    std::set<uint64_t> plain;
    std::mt19937_64 rng(7);
    auto any_id = [&] { return Id(uint16_t(rng() % 4), rng() % 6000 + (rng() % 3 ? 0 : uint64_t(1) << 30)); };
    for (int i = 0; i < 200000; ++i) {
        Id id = any_id();
        bool on = rng() % 3 != 0;
        s.set(id, on);
        if (on) plain.insert(id.v);
        else plain.erase(id.v);
        Id probe = any_id();
        REQUIRE(s.has(probe) == (plain.count(probe.v) == 1));
    }
    for (uint64_t v : plain) CHECK(s.has(Id(v)));
    for (uint64_t v : plain) s.set(Id(v), false);
    s.set(far, false);
    CHECK(s.pages() == 0);
}

TEST_CASE("receiving: over TCP, a device sending far faster than the node applies is read only to the receive backlog, and every write lands") {
    // More than the kernel buffers of a loopback connection hold, so only the node not reading can hold the sender back.
    constexpr size_t kKernelBuffers = size_t(8) << 20;
    Timing t{60, 2, 100000};
    t.apply_budget = size_t(64) << 10;
    t.receive_backlog = size_t(256) << 10;
    auto node = test_world(0, size_t(1) << 30);
    Server server(*node, 7, t);
    register_types(*node);
    auto listener = TcpListener::listen(0);
    REQUIRE(listener);
    auto device_end = tcp_connect("127.0.0.1", listener->port());
    std::unique_ptr<sync::Link> node_end;
    for (int i = 0; i < 2000 && !node_end; ++i) {
        node_end = listener->accept();
        if (!node_end) std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    REQUIRE(node_end);
    RawDevice raw(server, *node, 9292, {std::move(node_end), std::move(device_end)});
    REQUIRE(raw.device);
    TypeId path = node->type<ss::Path>();
    size_t sent = 0, most = 0;
    uint64_t b = 0;
    while (sent < 4 * kKernelBuffers) {
        FrameWriter f;
        for (int j = 0; j < 100; ++j) {
            begin_batch(f, raw.epoch, ++b);
            Id id(raw.device, b);
            create(f, id);
            ss::Path p{1024, {}};
            for (size_t i = 0; i < 1024; ++i) p.pts[i] = float(b) + float(i);
            f.begin(Msg::Set);
            f.w.id(id);
            f.w.u32(path);
            f.w.u32(0);
            pack_value(f.w, &p, sizeof(p), t.zero_run);
            f.end();
            end_batch(f);
        }
        sent += f.w.size();
        raw.send(f);
        node->step();
        most = std::max(most, server.unapplied());
    }
    Id last(raw.device, b);
    for (int i = 0; i < 20000 && !node->alive(last); ++i) {
        raw.link->send(nullptr, 0);
        node->step();
        most = std::max(most, server.unapplied());
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    REQUIRE(node->alive(last));
    CHECK(node->get<ss::Path>(last)->pts[7] == float(b) + 7);
    CHECK(most <= t.receive_backlog + 2 * t.chunk_bytes + (size_t(8) << 10));
}

TEST_CASE("bucket index: a bucket read lists each live id once, however often it was added") {
    auto w = test_world(0, size_t(1) << 30);
    BucketIndex index;
    Id a = w->create(), b = w->create();
    for (int i = 0; i < 1000; ++i) index.add(a);
    index.add(b);
    w->destroy(b);
    std::vector<Id> seen;
    for (uint32_t bucket : {bucket_of(a), bucket_of(b)}) index.each(bucket, *w, [&](Id id) { seen.push_back(id); });
    CHECK(seen == std::vector<Id>{a});
}

TEST_CASE("payloads: a transfer restarted from an older offset still completes what an earlier one began") {
    auto w = test_world(0, size_t(1) << 30);
    std::vector<std::byte> data(40000);
    for (size_t i = 0; i < data.size(); ++i) data[i] = std::byte(i * 31 + 7);
    Hash128 h = content_hash(data.data(), data.size());
    Timing t;
    t.chunk_bytes = 8192;
    Assembly downloads;
    auto chunk = [&](uint64_t offset, size_t n) {
        Writer out;
        out.u64(h.lo);
        out.u64(h.hi);
        out.u64(0);
        out.u64(0);
        out.u64(data.size());
        out.u64(offset);
        out.bytes(data.data() + offset, n);
        Reader r(out.buf());
        Hash128 done;
        return downloads.add(r, w->payloads(), 1, t, done);
    };
    CHECK(!chunk(0, 8192));
    CHECK(!chunk(8192, 7913));
    bool complete = false;
    for (uint64_t offset = 8192; offset < data.size(); offset += 8192) complete = chunk(offset, std::min<size_t>(8192, data.size() - offset));
    CHECK(complete);
    CHECK(w->payloads().get(h));
}
