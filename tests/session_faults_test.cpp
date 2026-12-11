// The session under faults: offline deletes, rejoins, replaced links, crashes, bad input, slow readers, payload transfers.
#include <chrono>
#include <cmath>
#include <fstream>
#include <thread>

#include "davinci/lib/board.hpp"
#include "davinci/tcp.hpp"
#include "session_rig.hpp"

namespace {

void copy_tree(const std::string& from, const std::string& to) { std::filesystem::copy(from, to, std::filesystem::copy_options::recursive); }

struct WelcomeSeen {
    uint16_t device = 0;
    uint64_t epoch = 0, applied = 0, msgs = 0;
};

void send_hello(sync::Link& l, uint64_t key) {
    FrameWriter f;
    f.begin(Msg::Hello);
    f.w.u16(kProtocol);
    f.w.u64(key);
    f.w.u64(0);
    f.w.u64(0);
    f.w.u64(0);
    f.w.u32(0);
    f.w.u32(0);
    f.w.u64(0);
    f.w.u64(0);
    f.w.u64(0);
    f.w.u64(0);
    f.w.u64(0);
    f.end();
    l.send(f.w.buf().data(), f.w.size());
}

WelcomeSeen read_welcome(sync::Link& l) {
    WelcomeSeen out;
    std::vector<std::byte> in;
    l.recv(in);
    each_frame(in, [&](Msg kind, Reader& r) {
        if (kind != Msg::Welcome) return;
        out.device = r.u16();
        r.u64();
        r.u64();
        r.u64();
        r.id();
        r.u64();
        out.epoch = r.u64();
        out.applied = r.u64();
        out.msgs = r.u64();
    });
    return out;
}

void chunk(Writer& w, Hash128 h, Hash128 base, uint64_t size, uint64_t offset, const void* p, size_t n) {
    w.u64(h.lo);
    w.u64(h.hi);
    w.u64(base.lo);
    w.u64(base.hi);
    w.u64(size);
    w.u64(offset);
    w.bytes(p, n);
}

// Counts what flush hands it, and claims to still hold `pending` unsent bytes.
class HeldLink : public sync::Link {
public:
    size_t pending = 0;
    std::vector<std::byte> sent;
    bool send(const std::byte* p, size_t n) override {
        sent.insert(sent.end(), p, p + n);
        return true;
    }
    void recv(std::vector<std::byte>&) override {}
    bool up() const override { return true; }
    void close() override {}
    size_t unsent() const override { return pending; }
};

std::vector<Msg> kinds(std::vector<std::byte> bytes) {
    std::vector<Msg> out;
    each_frame(bytes, [&](Msg k, Reader&) { out.push_back(k); });
    return out;
}

} // namespace

TEST_CASE("faults: an element its iPad deleted offline stays deleted after a snapshot on return") {
    Timing t{60, 2, 2};
    t.catch_up_steps = 10;
    Rig rig(1, t);
    Id x = rig.ip(0).create();
    rig.ip(0).set(x, ss::Note{1, 1});
    rig.run(6);
    REQUIRE(rig.node->alive(x));
    rig.cl(0).disconnect();
    rig.run(2);
    rig.ip(0).destroy(x);
    rig.ip(0).step();
    Id z = rig.node->create();
    rig.node->step();
    rig.node->destroy(z);
    for (int i = 0; i < 30; ++i) rig.node->step();
    rig.connect(0);
    rig.run(70);
    CHECK(!rig.ip(0).alive(x));
    CHECK(!rig.node->alive(x));
}

TEST_CASE("faults: an element its iPad deleted offline stays deleted after a catch-up on return") {
    Rig rig(1);
    Id x = rig.ip(0).create();
    rig.ip(0).set(x, ss::Note{1, 1});
    rig.ip(0).step();
    rig.node->step();
    REQUIRE(rig.node->alive(x));
    rig.cl(0).disconnect();
    rig.run(2);
    rig.ip(0).destroy(x);
    rig.ip(0).step();
    rig.connect(0);
    rig.run(70);
    CHECK(!rig.ip(0).alive(x));
    CHECK(!rig.node->alive(x));
}

TEST_CASE("faults: an iPad back without its session file numbers on from what the node applied") {
    TempDir dir;
    Rig rig(1);
    Id n = rig.node->create();
    rig.node->set(n, ss::Note{1, 1});
    save::Config cfg;
    cfg.sync_every = 100000;
    auto saver = std::make_unique<save::Saver>(*rig.node, dir.path, 42, cfg);
    rig.run(4);
    for (int i = 0; i < 3; ++i) {
        Id a = rig.ip(0).create();
        rig.ip(0).set(a, ss::Note{float(i), 1});
        rig.ip(0).set(n, ss::Note{float(10 + i), 1});
        rig.run(3);
    }
    rig.cl(0).disconnect();
    rig.run(2);
    saver->flush();
    rig.run(4);
    rig.ipads[0].client.reset();
    rig.ipads[0].world = test_world(0, size_t(1) << 30);
    rig.ipads[0].client = std::make_unique<Client>(rig.ip(0), 3000, rig.timing);
    rig.connect(0);
    rig.run(6);
    REQUIRE(rig.cl(0).joined());
    Id b = rig.ip(0).create();
    rig.ip(0).set(b, ss::Note{99, 9});
    uint64_t req = rig.ip(0).set(n, ss::Note{77, 7});
    rig.run(40);
    CHECK(rig.node->alive(b));
    CHECK(rig.node->get<ss::Note>(n)->size == 77);
    CHECK(status_of(rig.ip(0), req) == Status::Applied);
}

TEST_CASE("faults: an iPad with a damaged session file rejoins and its new work is applied") {
    TempDir dir;
    Rig rig(0);
    Id n = rig.node->create();
    rig.node->set(n, ss::Note{1, 1});
    std::string storage = dir.path + "/c";
    rig.add(storage);
    rig.run(6);
    Id a = rig.ip(0).create();
    rig.ip(0).set(a, ss::Note{1, 1});
    rig.ip(0).set(n, ss::Note{2, 2});
    rig.run(8);
    rig.cl(0).flush_storage();
    rig.cl(0).disconnect();
    rig.run(2);
    rig.ipads[0].client.reset();
    {
        std::ofstream f(storage + "/session", std::ios::binary | std::ios::trunc);
        f << "not a session";
    }
    rig.ipads[0].client = std::make_unique<Client>(rig.ip(0), 3000, rig.timing, storage);
    rig.connect(0);
    rig.run(6);
    Id b = rig.ip(0).create();
    rig.ip(0).set(b, ss::Note{5, 5});
    uint64_t req = rig.ip(0).set(n, ss::Note{6, 6});
    rig.run(10);
    CHECK(rig.node->alive(b));
    CHECK(rig.node->get<ss::Note>(n)->size == 6);
    CHECK(status_of(rig.ip(0), req) == Status::Applied);
}

TEST_CASE("faults: a session file that cannot be written is reported once, and writing resumes when it can") {
    TempDir dir;
    Rig rig(0);
    Id n = rig.node->create();
    rig.node->set(n, ss::Note{1, 1});
    std::string storage = dir.path + "/c";
    rig.add(storage);
    std::vector<std::string> errors;
    rig.ip(0).on_error = [&](const std::string& e) { errors.push_back(e); };
    rig.run(6);
    rig.cl(0).flush_storage();
    std::filesystem::create_directory(storage + "/session.tmp");
    for (int k = 2; k < 12; ++k) {
        rig.node->set(n, ss::Note{float(k), 1});
        rig.run(2);
        rig.cl(0).flush_storage();
    }
    auto about_session = [&] { return std::count_if(errors.begin(), errors.end(), [](const std::string& e) { return e.find("session file") != std::string::npos; }); };
    CHECK(about_session() == 1);
    std::filesystem::remove(storage + "/session.tmp");
    for (int k = 12; k < 16; ++k) {
        rig.node->set(n, ss::Note{float(k), 1});
        rig.run(2);
        rig.cl(0).flush_storage();
    }
    CHECK(about_session() == 1);
    CHECK(!std::filesystem::exists(storage + "/session.tmp"));
}

TEST_CASE("faults: an older session file never replays what the node applied, and new work still goes") {
    TempDir dir;
    Rig rig(0);
    Id n = rig.node->create();
    rig.node->set(n, ss::Note{1, 1});
    std::string storage = dir.path + "/c";
    rig.add(storage);
    rig.run(6);
    rig.ip(0).set(n, ss::Note{2, 2});
    rig.run(1);
    rig.cl(0).flush_storage();
    copy_tree(storage, dir.path + "/old");
    rig.run(8);
    rig.ip(0).set(n, ss::Note{3, 3});
    rig.run(8);
    REQUIRE(rig.node->get<ss::Note>(n)->size == 3);
    rig.cl(0).flush_storage();
    rig.cl(0).disconnect();
    rig.run(2);
    rig.ipads[0].client.reset();
    std::filesystem::copy_file(dir.path + "/old/session", storage + "/session", std::filesystem::copy_options::overwrite_existing);
    rig.ipads[0].client = std::make_unique<Client>(rig.ip(0), 3000, rig.timing, storage);
    rig.connect(0);
    rig.run(10);
    CHECK(rig.node->get<ss::Note>(n)->size == 3);
    Id b = rig.ip(0).create();
    rig.ip(0).set(b, ss::Note{4, 4});
    uint64_t req = rig.ip(0).set(n, ss::Note{4, 4});
    rig.run(10);
    CHECK(rig.node->alive(b));
    CHECK(rig.node->get<ss::Note>(n)->size == 4);
    CHECK(status_of(rig.ip(0), req) == Status::Applied);
}

TEST_CASE("faults: the old link's last batch, applied in the step the new Hello arrives, is counted in its Welcome") {
    auto node = test_world(0, size_t(1) << 30);
    Server server(*node, 1, Timing{60, 2, 2});
    register_types(*node);
    auto batch = [&](sync::Link& l, uint64_t epoch, uint64_t seq, Id id) {
        FrameWriter f;
        begin_batch(f, epoch, seq);
        create(f, id);
        end_batch(f);
        l.send(f.w.buf().data(), f.w.size());
    };
    auto [a_node, a] = loop_pair();
    server.attach(std::move(a_node));
    send_hello(*a, 77);
    node->step();
    WelcomeSeen wa = read_welcome(*a);
    REQUIRE(wa.device != 0);
    Id x(wa.device, 1), y(wa.device, 2);
    batch(*a, wa.epoch, 1, x);
    auto [b_node, b] = loop_pair();
    server.attach(std::move(b_node));
    send_hello(*b, 77);
    node->step();
    REQUIRE(node->alive(x));
    WelcomeSeen wb = read_welcome(*b);
    CHECK(wb.applied == 1);
    batch(*b, wb.epoch, 1, y);
    node->step();
    CHECK(!node->alive(y));
}

TEST_CASE("faults: frames a peer should never send are refused, and the node keeps running") {
    auto node = test_world(0, size_t(1) << 30);
    Timing t{60, 2, 2};
    t.chunk_bytes = 1024;
    t.max_payload = 1 << 20;
    Server server(*node, 1, t);
    register_types(*node);
    RawDevice a(server, *node, 59);
    REQUIRE(a.device != 0);
    uint64_t seq = 0;
    auto batch = [&](auto&& body) {
        FrameWriter f;
        begin_batch(f, a.epoch, ++seq);
        body(f);
        end_batch(f);
        a.send(f);
        node->step();
    };
    Id zero(a.device, 0), huge(a.device, uint64_t(1) << 40), ok(a.device, 5);
    batch([&](FrameWriter& f) { create(f, zero); });
    batch([&](FrameWriter& f) { create(f, huge); });
    batch([&](FrameWriter& f) { create(f, ok); });
    CHECK(!node->alive(zero));
    CHECK(!node->alive(huge));
    REQUIRE(node->alive(ok));
    batch([&](FrameWriter& f) {
        f.begin(Msg::Destroy);
        f.w.id(ok);
        f.w.u32(0);
        f.end();
    });
    REQUIRE(!node->alive(ok));
    std::vector<std::byte> drain;
    a.link->recv(drain);
    batch([&](FrameWriter& f) { create(f, ok); });
    CHECK(!node->alive(ok));
    node->step();
    std::vector<std::byte> back;
    a.link->recv(back);
    bool told = false;
    each_frame(back, [&](Msg k, Reader& r) { told |= k == Msg::Destroy && r.id() == ok; });
    CHECK(told);

    size_t before = node->payloads().count();
    std::vector<std::byte> bytes(2048, std::byte{7});
    Hash128 h = content_hash(bytes.data(), bytes.size());
    auto send_chunk = [&](uint64_t size, uint64_t offset, size_t n, Hash128 hash) {
        FrameWriter f;
        f.begin(Msg::BlobChunk);
        chunk(f.w, hash, {}, size, offset, bytes.data(), n);
        f.end();
        a.send(f);
        node->step();
    };
    send_chunk(uint64_t(1) << 40, 0, 16, h);
    send_chunk(2048, 0, 2048, h);
    send_chunk(2048, 4096, 16, h);
    send_chunk(16, 0, 16, h);
    CHECK(node->payloads().count() == before);
    FrameWriter want;
    want.begin(Msg::BlobWant);
    want.w.u64(123);
    want.w.u64(456);
    want.w.u64(0);
    want.w.u64(0);
    want.w.u64(0);
    want.end();
    a.send(want);
    FrameWriter junk;
    junk.begin(Msg::Reliable);
    junk.w.u64(a.epoch);
    junk.w.u64(1);
    junk.w.u8(200);
    junk.end();
    a.send(junk);
    FrameWriter cut;
    cut.begin(Msg::Set);
    cut.w.id(ok);
    cut.w.u32(1);
    cut.w.u32(0);
    cut.w.var(1 << 30);
    cut.end();
    a.send(cut);
    node->step();
    node->step();
    CHECK(node->payloads().count() == before);
}

TEST_CASE("faults: after a node restart that lost journal steps, its messages are numbered past what the iPad applied") {
    TempDir dir, copy;
    Rig rig(1);
    Id n = rig.node->create();
    rig.node->set(n, ss::Note{1, 1});
    save::Config cfg;
    cfg.sync_every = 100000;
    auto saver = std::make_unique<save::Saver>(*rig.node, dir.path, 42, cfg);
    rig.run(4);
    uint64_t first = rig.ip(0).set(n, ss::Note{2, 2});
    rig.run(6);
    REQUIRE(status_of(rig.ip(0), first) == Status::Applied);
    saver->flush();
    copy_tree(dir.path, copy.path + "/disk");
    for (int i = 0; i < 3; ++i) {
        rig.ip(0).set(n, ss::Note{float(3 + i), 1});
        rig.run(4);
    }
    rig.cl(0).disconnect();
    saver.reset();
    rig.server.reset();
    rig.node.reset();
    save::Loaded l = save::load(copy.path + "/disk", size_t(1) << 30);
    REQUIRE(l.world);
    rig.node = std::move(l.world);
    rig.server = std::make_unique<Server>(*rig.node, 42, rig.timing);
    rig.connect(0);
    rig.run(8);
    uint64_t later = rig.ip(0).set(n, ss::Note{9, 9});
    rig.run(8);
    CHECK(status_of(rig.ip(0), later) == Status::Applied);
    CHECK(rig.node->get<ss::Note>(n)->size == 9);
}

TEST_CASE("faults: an upload cut off after a node restart, then an offline delete, still deletes on the node") {
    TempDir dir;
    Rig rig(1);
    auto saver = std::make_unique<save::Saver>(*rig.node, dir.path, 42);
    Id x = rig.ip(0).create();
    rig.ip(0).set(x, ss::Note{1, 1});
    rig.run(6);
    REQUIRE(rig.node->alive(x));
    saver.reset();
    rig.server.reset();
    rig.node.reset();
    save::Loaded l = save::load(dir.path, size_t(1) << 30);
    REQUIRE(l.world);
    rig.node = std::move(l.world);
    rig.server = std::make_unique<Server>(*rig.node, 42, rig.timing);
    REQUIRE(rig.node->alive(x));
    rig.connect(0);
    rig.node->step();
    rig.stats(0).lose_sends = true;
    rig.ip(0).step();
    rig.run(2);
    rig.cl(0).disconnect();
    rig.run(2);
    rig.ip(0).destroy(x);
    rig.ip(0).step();
    rig.connect(0);
    rig.run(10);
    CHECK(!rig.node->alive(x));
    CHECK(!rig.ip(0).alive(x));
}

TEST_CASE("faults: an iPad's NotSaved element outlives a node restart and returns to the node") {
    TempDir dir;
    Rig rig(0);
    rig.node->component<save::NotSaved>(Storage::Sparse, kTypeNoSave);
    rig.add();
    rig.run(6);
    auto saver = std::make_unique<save::Saver>(*rig.node, dir.path, 42);
    rig.run(2);
    Id scratch = rig.ip(0).create();
    rig.ip(0).set(scratch, ss::Note{1, 1});
    rig.ip(0).add<save::NotSaved>(scratch);
    Id kept = rig.ip(0).create();
    rig.ip(0).set(kept, ss::Note{2, 2});
    rig.run(6);
    REQUIRE(rig.node->alive(scratch));
    saver->flush();
    saver.reset();
    rig.server.reset();
    rig.node.reset();
    save::Loaded l = save::load(dir.path, size_t(1) << 30);
    REQUIRE(l.world);
    rig.node = std::move(l.world);
    rig.server = std::make_unique<Server>(*rig.node, 42, rig.timing);
    REQUIRE(!rig.node->alive(scratch));
    REQUIRE(rig.node->alive(kept));
    rig.connect(0);
    rig.run(12);
    CHECK(rig.ip(0).alive(scratch));
    CHECK(rig.node->alive(scratch));
    CHECK(rig.node->get<ss::Note>(scratch)->size == 1);
    CHECK(rig.node->alive(kept));
}

TEST_CASE("faults: an iPad restored from an older save of its world and session gets back what it drew since") {
    TempDir dir;
    Rig rig(0);
    std::string world_dir = dir.path + "/w", storage = dir.path + "/c";
    rig.add(storage);
    rig.run(6);
    auto saver = std::make_unique<save::Saver>(rig.ip(0), world_dir, 1);
    Id x = rig.ip(0).create();
    rig.ip(0).set(x, ss::Note{1, 1});
    rig.run(6);
    saver->flush();
    rig.run(2);
    rig.cl(0).flush_storage();
    copy_tree(world_dir, dir.path + "/w0");
    copy_tree(storage, dir.path + "/c0");
    Id y = rig.ip(0).create();
    rig.ip(0).set(y, ss::Note{2, 2});
    rig.run(10);
    REQUIRE(rig.node->alive(y));
    rig.cl(0).disconnect();
    saver.reset();
    rig.ipads[0].client.reset();
    rig.ipads[0].world.reset();
    save::Loaded l = save::load(dir.path + "/w0", size_t(1) << 30);
    REQUIRE(l.world);
    rig.ipads[0].world = std::move(l.world);
    rig.ipads[0].client = std::make_unique<Client>(rig.ip(0), 3000, rig.timing, dir.path + "/c0");
    REQUIRE(!rig.ip(0).alive(y));
    rig.connect(0);
    rig.run(60);
    CHECK(rig.node->alive(x));
    CHECK(rig.node->alive(y));
    CHECK(rig.ip(0).alive(y));
    Id z = rig.ip(0).create();
    rig.run(10);
    CHECK(z != y);
    CHECK(rig.node->alive(z));
}

TEST_CASE("faults: live values go rounded between exact sends, and the exact value repairs them when changes stop") {
    Rig rig(2, Timing{60, 8, 100000});
    Id pen = rig.ip(0).create();
    rig.ip(0).set(pen, ss::Note{0, 1});
    TypeId note = rig.ip(0).type<ss::Note>();
    live_sync(rig.ip(0), pen, 60, 0.5f, std::span<const TypeId>(&note, 1));
    rig.run(6);
    REQUIRE(rig.ip(1).alive(pen));
    bool rounded = false;
    float last = 0;
    for (int i = 1; i <= 6; ++i) {
        last = float(i) * 0.3f;
        rig.ip(0).set(pen, ss::Note{last, 1});
        rig.run(1);
        float seen = rig.ip(1).get<ss::Note>(pen)->size;
        rounded |= seen != 0 && seen == std::round(seen / 0.5f) * 0.5f && seen != float(i) * 0.3f;
    }
    CHECK(rounded);
    rig.run(20);
    CHECK(rig.node->get<ss::Note>(pen)->size == last);
    CHECK(rig.ip(1).get<ss::Note>(pen)->size == last);
}

TEST_CASE("faults: a slow reader never makes the node queue a payload without bound, and later changes still arrive") {
    Timing t{60, 2, 100000};
    auto node = test_world(0, size_t(1) << 30);
    Server server(*node, 7, t);
    register_types(*node);
    auto listener = TcpListener::listen(0);
    REQUIRE(listener);
    auto pad = test_world(0, size_t(1) << 30);
    Client client(*pad, 91, t);
    client.connect(tcp_connect("127.0.0.1", listener->port()));
    auto pump_until = [&](auto done, bool pad_reads) {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!done() && std::chrono::steady_clock::now() < deadline) {
            if (auto l = listener->accept()) server.attach(std::move(l));
            node->step();
            if (pad_reads) pad->step();
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    };
    pump_until([&] { return client.joined(); }, true);
    REQUIRE(client.joined());
    std::vector<uint32_t> big(4 << 20);
    for (size_t i = 0; i < big.size(); ++i) big[i] = uint32_t(i * 2654435761u);
    Hash128 h = node->payloads().put(big.data(), big.size() * 4, node->step_number());
    Id holder = node->create(), n = node->create();
    node->set(holder, ss::Pic{h});
    node->set(n, ss::Note{1, 1});
    pump_until([&] { return pad->alive(holder) && pad->alive(n); }, true);
    REQUIRE(pad->alive(n));
    client.want(h);
    pad->step();
    int stalled = 0;
    pump_until([&] { return ++stalled > 150; }, false);
    CHECK(server.connected() == 1);
    node->set(n, ss::Note{2, 1});
    pump_until([&] { return pad->get<ss::Note>(n)->size == 2; }, true);
    CHECK(pad->get<ss::Note>(n)->size == 2);
    pump_until([&] { return pad->payloads().get(h) != nullptr; }, true);
    REQUIRE(pad->payloads().get(h));
    CHECK(std::memcmp(pad->payloads().get(h)->data(), big.data(), big.size() * 4) == 0);
    CHECK(server.connected() == 1);
}

TEST_CASE("faults: payload transfers resume in order, extend a base, and refuse a wrong hash, a lost base or a stale upload") {
    Timing t;
    Payloads store;
    std::vector<std::byte> data(1000);
    for (size_t i = 0; i < data.size(); ++i) data[i] = std::byte(i * 7);
    Hash128 h = content_hash(data.data(), data.size());
    Hash128 done;
    auto add = [&](Assembly& a, Hash128 hash, Hash128 base, uint64_t size, uint64_t off, const std::byte* p, size_t n, uint64_t step = 1) {
        Writer w;
        chunk(w, hash, base, size, off, p, n);
        Reader r(w.buf());
        return a.add(r, store, step, t, done);
    };
    Assembly a;
    CHECK(!add(a, h, {}, 1000, 0, data.data(), 400));
    CHECK(!add(a, h, {}, 1000, 600, data.data() + 600, 400));
    Hash128 base_seen;
    CHECK(a.have(h, base_seen) == 400);
    CHECK(add(a, h, {}, 1000, 400, data.data() + 400, 600));
    CHECK(store.get(h));

    std::vector<std::byte> wrong(data);
    wrong[10] = std::byte{1};
    Assembly b;
    CHECK(!add(b, content_hash(wrong.data(), 999), {}, 1000, 0, wrong.data(), 1000));

    Payloads& s2 = store;
    std::vector<std::byte> grown(data);
    grown.insert(grown.end(), 300, std::byte{9});
    Hash128 g = content_hash(grown.data(), grown.size());
    Assembly c;
    CHECK(add(c, g, h, 300, 0, grown.data() + 1000, 300));
    CHECK(s2.get(g));
    Payloads fresh;
    Assembly d;
    Writer w;
    chunk(w, g, h, 300, 0, grown.data() + 1000, 300);
    Reader r(w.buf());
    CHECK(!d.add(r, fresh, 1, t, done));

    Assembly e;
    add(e, h, {}, 1000, 0, data.data(), 100, 5);
    e.expire(100, 50);
    CHECK(e.size() == 0);
    CHECK(prefix_of(store.get(h), grown) == 1000);
    CHECK(prefix_of(store.get(h), wrong) == 0);
}

TEST_CASE("faults: an iPad that crashes after deciding a forwarded request takes the decided value back from the node") {
    TempDir dir;
    Rig rig(0);
    std::string storage = dir.path + "/c";
    rig.add(storage);
    rig.add();
    rig.run(6);
    Id e = rig.ip(0).create();
    rig.ip(0).set(e, ss::Note{1, 1});
    rig.run(6);
    save::Config cfg;
    cfg.sync_every = 100000;
    auto saver = std::make_unique<save::Saver>(rig.ip(0), dir.path + "/w", 1, cfg);
    rig.run(2);
    saver->flush();
    copy_tree(dir.path + "/w", dir.path + "/saved");
    int decided = 0;
    rig.cl(0).request_policy = [&](World&, const RequestView&) {
        ++decided;
        return true;
    };
    rig.ip(1).set(e, ss::Note{7, 7});
    rig.run(6);
    REQUIRE(decided == 1);
    REQUIRE(rig.node->get<ss::Note>(e)->size == 7);
    rig.cl(0).flush_storage();
    saver.reset();
    rig.ipads[0].client.reset();
    rig.ipads[0].world.reset();
    save::Loaded l = save::load(dir.path + "/saved", size_t(1) << 30);
    REQUIRE(l.world);
    rig.ipads[0].world = std::move(l.world);
    REQUIRE(rig.ip(0).get<ss::Note>(e)->size == 1);
    rig.ipads[0].client = std::make_unique<Client>(rig.ip(0), 3000, rig.timing, storage);
    rig.cl(0).request_policy = [&](World&, const RequestView&) {
        ++decided;
        return true;
    };
    rig.connect(0);
    rig.run(10);
    CHECK(decided == 1);
    CHECK(rig.ip(0).get<ss::Note>(e)->size == 7);
    CHECK(rig.node->get<ss::Note>(e)->size == 7);
}

TEST_CASE("lanes: input always goes; messages, live and payloads wait while the link is backed up, then share it in that order") {
    Timing t;
    t.link_backlog = 100 << 10;
    t.bulk_budget = 100 << 10;
    t.chunk_bytes = 16 << 10;
    Lanes lanes;
    HeldLink link;
    std::vector<std::byte> a(64 << 10, std::byte{1}), b(64 << 10, std::byte{2});
    Hash128 ha = content_hash(a.data(), a.size()), hb = content_hash(b.data(), b.size());
    lanes.transfer(ha, std::make_shared<std::vector<std::byte>>(a), {}, 0, 0);
    lanes.transfer(hb, std::make_shared<std::vector<std::byte>>(b), {}, 0, 0);
    auto queue_traffic = [&] {
        FrameWriter& in = lanes.lane(Lane::Input);
        in.begin(Msg::Hello);
        in.end();
        FrameWriter& m = lanes.lane(Lane::Messages);
        m.begin(Msg::Ack);
        m.w.u64(1);
        m.w.u64(2);
        m.end();
        FrameWriter live;
        live.begin(Msg::Live);
        live.w.u64(0);
        live.end();
        lanes.live(Id(1, 1), live.w.buf().data(), live.w.size());
    };
    queue_traffic();
    link.pending = 100 << 10;
    lanes.flush(link, t);
    std::vector<Msg> held = kinds(link.sent);
    CHECK(std::count(held.begin(), held.end(), Msg::Hello) == 1);
    CHECK(std::count(held.begin(), held.end(), Msg::Ack) == 0);
    CHECK(std::count(held.begin(), held.end(), Msg::Live) == 0);
    CHECK(std::count(held.begin(), held.end(), Msg::BlobChunk) == 0);
    link.sent.clear();
    link.pending = 0;
    queue_traffic();
    lanes.flush(link, t);
    std::vector<Msg> order = kinds(link.sent);
    REQUIRE(order.size() >= 6);
    CHECK(order[0] == Msg::Hello);
    CHECK(order[1] == Msg::Ack);
    CHECK(order[2] == Msg::Ack);
    CHECK(order[3] == Msg::Live);
    std::vector<Hash128> chunks;
    std::vector<std::byte> sent = link.sent;
    each_frame(sent, [&](Msg k, Reader& r) {
        if (k == Msg::BlobChunk) chunks.push_back(Hash128{r.u64(), r.u64()});
    });
    REQUIRE(chunks.size() >= 3);
    CHECK(chunks[0] != chunks[1]);
    CHECK(chunks[1] != chunks[2]);
}

TEST_CASE("lanes: a live value goes every step while a large payload fills a link slower than the bulk budget") {
    Timing t;
    Lanes lanes;
    HeldLink link;
    lanes.transfer(Hash128{1, 2}, std::make_shared<const std::vector<std::byte>>(size_t(64) << 20), {}, 0, 0);
    int with_live = 0;
    size_t chunks = 0;
    for (int step = 0; step < 120; ++step) {
        link.pending -= std::min(link.pending, size_t(128) << 10);
        FrameWriter f;
        f.begin(Msg::Live);
        f.w.u64(0);
        f.w.u64(uint64_t(step));
        f.end();
        lanes.live(Id(1, 1), f.w.buf().data(), f.w.size());
        link.sent.clear();
        lanes.flush(link, t);
        link.pending += link.sent.size();
        std::vector<Msg> sent = kinds(link.sent);
        with_live += std::count(sent.begin(), sent.end(), Msg::Live) == 1;
        chunks += size_t(std::count(sent.begin(), sent.end(), Msg::BlobChunk));
    }
    CHECK(with_live == 120);
    CHECK(chunks > 0);
    CHECK(link.pending <= t.link_backlog + t.chunk_bytes);
}

TEST_CASE("delivery: code changes a payload field's delivery on the node; iPads hear of it and the board saves it") {
    TempDir dir;
    Rig rig(1);
    auto saver = std::make_unique<save::Saver>(*rig.node, dir.path, 42);
    TypeId pic = rig.node->type<ss::Pic>();
    REQUIRE(rig.node->store().type(pic).fields[0].delivery == Delivery::Pulled);
    rig.node->set_delivery(pic, "image", Delivery::Pushed);
    rig.run(4);
    TypeId there = rig.ip(0).type<ss::Pic>();
    CHECK(rig.ip(0).store().type(there).fields[0].delivery == Delivery::Pushed);
    saver->flush();
    saver.reset();
    save::Loaded l = save::load(dir.path, size_t(1) << 30);
    REQUIRE(l.world);
    CHECK(l.world->store().type(pic).fields[0].delivery == Delivery::Pushed);
}

TEST_CASE("timing: live intervals follow the root's step rate on both ends") {
    Rig rig(1);
    board::Library on_node(*rig.node), on_pad(rig.ip(0));
    on_node.open();
    on_pad.open();
    rig.node->set(on_node.root(), StepRate{30});
    rig.run(6);
    CHECK(steps_per_second(*rig.node) == 30);
    CHECK(steps_per_second(rig.ip(0)) == 30);
    LiveSync ls;
    ls.rate_hz = 15;
    CHECK(live_gap(ls, steps_per_second(rig.ip(0))) == 2);
}

TEST_CASE("faults: an iPad back from a crash keeps what it wrote since, though the node holds newer writes of its own from before the crash") {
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
    saver->flush();
    rig.cl(0).flush_storage();
    std::filesystem::copy(world_dir, dir.path + "/w0", std::filesystem::copy_options::recursive);
    std::filesystem::copy(storage, dir.path + "/c0", std::filesystem::copy_options::recursive);
    rig.ip(0).set(e, ss::Note{2, 1});
    rig.run(20);
    rig.ip(0).set(e, ss::Note{5, 1});
    rig.run(20);
    REQUIRE(rig.node->get<ss::Note>(e)->size == 5);
    rig.cl(0).disconnect();
    saver.reset();
    rig.ipads[0].client.reset();
    rig.ipads[0].world.reset();
    save::Loaded l = save::load(dir.path + "/w0", size_t(1) << 30);
    REQUIRE(l.world);
    rig.ipads[0].world = std::move(l.world);
    REQUIRE(rig.ip(0).get<ss::Note>(e)->size == 1);
    rig.ipads[0].client = std::make_unique<Client>(rig.ip(0), 3000, rig.timing, dir.path + "/c0");
    auto saver2 = std::make_unique<save::Saver>(rig.ip(0), dir.path + "/w0", 1, cfg);
    rig.ip(0).set(e, ss::Note{3, 1});
    rig.ip(0).step();
    rig.connect(0);
    rig.run(80);
    CHECK(rig.ip(0).get<ss::Note>(e)->size == 3);
    CHECK(rig.node->get<ss::Note>(e)->size == 3);
}

namespace {

// Summaries so rare that only the write path itself can bring the node a value.
constexpr uint32_t kNoSummaries = 1u << 20;

save::Config saved_by_hand() {
    save::Config cfg;
    cfg.sync_every = 1u << 30;
    cfg.snapshot_every = 1u << 30;
    return cfg;
}

// The first pad relaunched from a saved world and session file, with a saver on that world again.
std::unique_ptr<save::Saver> relaunch(Rig& rig, const std::string& world_dir, const std::string& storage) {
    rig.cl(0).disconnect();
    rig.ipads[0].client.reset();
    rig.ipads[0].world.reset();
    save::Loaded l = save::load(world_dir, size_t(1) << 30);
    REQUIRE(l.world);
    rig.ipads[0].world = std::move(l.world);
    rig.ipads[0].client = std::make_unique<Client>(rig.ip(0), 3000, rig.timing, storage);
    return std::make_unique<save::Saver>(rig.ip(0), world_dir, 1, saved_by_hand());
}

void rejoin(Rig& rig) {
    rig.connect(0);
    REQUIRE(step_until([&] { rig.run(1); }, [&] { return rig.cl(0).joined(); }));
}

} // namespace

TEST_CASE("faults: what an iPad writes after relaunching from its save, before it rejoins, reaches the node under the board's type numbers") {
    TempDir dir;
    Rig rig(0, Timing{60, 2, kNoSummaries});
    std::string world_dir = dir.path + "/w", storage = dir.path + "/c";
    rig.add(storage);
    rig.run(6);
    auto saver = std::make_unique<save::Saver>(rig.ip(0), world_dir, 1, saved_by_hand());
    Id e = rig.ip(0).create();
    rig.ip(0).set(e, ss::Note{1, 1});
    rig.run(20);
    REQUIRE(rig.node->get<ss::Note>(e)->size == 1);
    saver->flush();
    rig.cl(0).flush_storage();
    saver.reset();
    saver = relaunch(rig, world_dir, storage);
    rig.ip(0).set(e, ss::Note{2, 1});
    rig.ip(0).step();
    rejoin(rig);
    rig.run(20);
    CHECK(rig.node->get<ss::Note>(e)->size == 2);
    CHECK(rig.ip(0).get<ss::Note>(e)->size == 2);
}

TEST_CASE("faults: an iPad back from a crash lays the writes it still has queued over the node's newer copy, as the node applies them after it") {
    TempDir dir;
    Rig rig(0, Timing{60, 2, kNoSummaries});
    std::string world_dir = dir.path + "/w", storage = dir.path + "/c";
    rig.add(storage);
    rig.run(6);
    auto saver = std::make_unique<save::Saver>(rig.ip(0), world_dir, 1, saved_by_hand());
    Id e = rig.ip(0).create();
    rig.ip(0).set(e, ss::Note{1, 1});
    rig.run(20);
    rig.cl(0).disconnect();
    rig.ip(0).set(e, ss::Note{2, 1});
    rig.ip(0).step();
    saver->flush();
    rig.cl(0).flush_storage();
    copy_tree(world_dir, dir.path + "/w0");
    copy_tree(storage, dir.path + "/c0");
    rejoin(rig);
    rig.ip(0).set(e, ss::Note{3, 1});
    rig.run(20);
    REQUIRE(rig.node->get<ss::Note>(e)->size == 3);
    saver.reset();
    saver = relaunch(rig, dir.path + "/w0", dir.path + "/c0");
    REQUIRE(rig.ip(0).get<ss::Note>(e)->size == 2);
    rejoin(rig);
    rig.run(20);
    CHECK(rig.node->get<ss::Note>(e)->size == 2);
    CHECK(rig.ip(0).get<ss::Note>(e)->size == 2);
}

TEST_CASE("faults: an iPad back from a crash keeps a write made in the step the node's newer copy arrives, as it does one still queued") {
    TempDir dir;
    Rig rig(0, Timing{60, 2, kNoSummaries});
    std::string world_dir = dir.path + "/w", storage = dir.path + "/c";
    rig.add(storage);
    rig.run(6);
    auto saver = std::make_unique<save::Saver>(rig.ip(0), world_dir, 1, saved_by_hand());
    Id e = rig.ip(0).create();
    rig.ip(0).set(e, ss::Note{1, 1});
    rig.run(20);
    saver->flush();
    rig.cl(0).flush_storage();
    copy_tree(world_dir, dir.path + "/w0");
    copy_tree(storage, dir.path + "/c0");
    rig.ip(0).set(e, ss::Note{5, 1});
    rig.run(20);
    REQUIRE(rig.node->get<ss::Note>(e)->size == 5);
    saver.reset();
    saver = relaunch(rig, dir.path + "/w0", dir.path + "/c0");
    REQUIRE(rig.ip(0).get<ss::Note>(e)->size == 1);
    rig.connect(0);
    float written = 10;
    bool kept = true;
    auto write_and_step = [&] {
        rig.ip(0).set(e, ss::Note{++written, 1});
        rig.run(1);
        kept = kept && rig.ip(0).get<ss::Note>(e)->size == written;
    };
    REQUIRE(step_until(write_and_step, [&] { return rig.cl(0).joined(); }));
    CHECK(kept);
    rig.run(20);
    CHECK(rig.node->get<ss::Note>(e)->size == written);
    CHECK(rig.ip(0).get<ss::Note>(e)->size == written);
}

TEST_CASE("faults: a returning iPad's catch-up carries what changed in the first node step after the last it had") {
    Rig rig(1, Timing{60, 2, kNoSummaries});
    Id e = rig.node->create();
    rig.node->set(e, ss::Note{1, 1});
    Id gone = rig.node->create();
    rig.run(10);
    REQUIRE(rig.ip(0).get<ss::Note>(e)->size == 1);
    REQUIRE(rig.ip(0).alive(gone));
    rig.cl(0).disconnect();
    rig.node->set(e, ss::Note{2, 1});
    rig.node->destroy(gone);
    rig.run(3);
    rig.connect(0);
    REQUIRE(step_until([&] { rig.run(1); }, [&] { return rig.cl(0).joined(); }));
    CHECK(rig.ip(0).get<ss::Note>(e)->size == 2);
    CHECK(!rig.ip(0).alive(gone));
}

TEST_CASE("visibility: an element hidden while an iPad was away, which it made its own element under, still goes from it when deleted") {
    Rig rig(1);
    Id h = rig.node->create();
    rig.node->set(h, ss::Note{1, 1});
    rig.run(6);
    REQUIRE(rig.ip(0).alive(h));
    rig.cl(0).disconnect();
    rig.node->set(h, Audience{sorted_list(*rig.node, {rig.viewer(0).v}), AudienceMode::Except});
    Id mine = rig.ip(0).create(h);
    rig.ip(0).set(mine, ss::Note{2, 2});
    rig.run(4);
    rig.connect(0);
    rig.run(20);
    REQUIRE(rig.node->alive(mine));
    REQUIRE(rig.ip(0).alive(h));
    rig.node->destroy(h);
    rig.run(20);
    CHECK(!rig.ip(0).alive(h));
}

TEST_CASE("visibility: an element hidden while an iPad was away and deleted before the iPad's own element made under it arrives goes from the iPad") {
    Rig rig(1);
    Id h = rig.node->create();
    rig.node->set(h, ss::Note{1, 1});
    rig.run(6);
    REQUIRE(rig.ip(0).alive(h));
    rig.cl(0).disconnect();
    rig.node->set(h, Audience{sorted_list(*rig.node, {rig.viewer(0).v}), AudienceMode::Except});
    Id mine = rig.ip(0).create(h);
    rig.ip(0).set(mine, ss::Note{2, 2});
    rig.run(4);
    rig.connect(0);
    for (int i = 0; i < 40 && rig.ip(0).alive(h) && rig.ip(0).has<ss::Note>(h); ++i) rig.run(1);
    REQUIRE(rig.ip(0).alive(h));
    REQUIRE(!rig.node->alive(mine));
    rig.node->destroy(h);
    rig.run(20);
    REQUIRE(rig.node->alive(mine));
    CHECK(!rig.ip(0).alive(h));
    CHECK(rig.ip(0).parent(mine) == rig.node->parent(mine));
}

TEST_CASE("visibility: a hidden element kept as the placement of an iPad's own element goes once that element moves out from under it") {
    Rig rig(1);
    Id a = rig.node->create();
    rig.node->set(a, ss::Note{1, 1});
    rig.run(6);
    REQUIRE(rig.ip(0).alive(a));
    Id c = rig.ip(0).create(a);
    rig.ip(0).set(c, ss::Note{2, 2});
    rig.run(6);
    rig.node->set(a, Audience{sorted_list(*rig.node, {rig.viewer(0).v}), AudienceMode::Except});
    rig.run(10);
    REQUIRE(rig.ip(0).alive(a));
    CHECK(!rig.ip(0).has<ss::Note>(a));
    rig.ip(0).set_parent(c, Id{});
    rig.run(10);
    CHECK(!rig.ip(0).alive(a));
    CHECK(rig.ip(0).alive(c));
}

TEST_CASE("faults: an iPad whose world belongs to another board is turned away with the reason, by its session file or its world alone") {
    TempDir dir;
    Rig rig(0);
    std::string storage = dir.path + "/c";
    rig.add(storage);
    rig.run(6);
    Id e = rig.ip(0).create();
    rig.ip(0).set(e, ss::Note{1, 1});
    rig.run(10);
    REQUIRE(rig.cl(0).board() == 42);
    rig.cl(0).flush_storage();
    rig.cl(0).disconnect();
    auto other = test_world(0, size_t(1) << 30);
    Server elsewhere(*other, 99, rig.timing);
    register_types(*other);
    std::vector<std::string> errors;
    rig.ip(0).on_error = [&](const std::string& m) { errors.push_back(m); };
    for (bool session_file : {true, false}) {
        if (!session_file) {
            rig.ipads[0].client.reset();
            std::filesystem::remove_all(storage);
            rig.ipads[0].client = std::make_unique<Client>(rig.ip(0), 3000, rig.timing, storage);
            REQUIRE(rig.cl(0).board() == 42);
        }
        auto [a, b] = loop_pair();
        elsewhere.attach(std::move(a));
        rig.cl(0).connect(std::move(b));
        for (int i = 0; i < 10; ++i) {
            other->step();
            rig.ip(0).step();
        }
        CHECK(rig.cl(0).refused());
        CHECK(!rig.cl(0).joined());
        CHECK(!other->alive(e));
    }
    auto about_board = std::count_if(errors.begin(), errors.end(), [](const std::string& m) { return m.find("serves board 63; start that board fresh") != std::string::npos; });
    CHECK(about_board == 2);
}

TEST_CASE("visibility: an element holding an iPad's own element, moved under one hidden from it, brings that ancestor as a placement") {
    Rig rig(1);
    Id hidden = rig.node->create();
    rig.node->set(hidden, ss::Note{1, 1});
    rig.node->set(hidden, Audience{sorted_list(*rig.node, {rig.viewer(0).v}), AudienceMode::Except});
    Id mid = rig.node->create();
    rig.node->set(mid, ss::Note{2, 2});
    rig.run(6);
    REQUIRE(!rig.ip(0).alive(hidden));
    REQUIRE(rig.ip(0).alive(mid));
    Id mine = rig.ip(0).create(mid);
    rig.ip(0).set(mine, ss::Note{3, 3});
    rig.run(6);
    rig.node->set_parent(mid, hidden);
    rig.run(10);
    REQUIRE(rig.ip(0).alive(hidden));
    CHECK(!rig.ip(0).has<ss::Note>(hidden));
    CHECK(rig.ip(0).parent(mid) == hidden);
    CHECK(rig.ip(0).parent(mine) == mid);
}

TEST_CASE("visibility: an iPad moving its own element out from under one hidden from it gets what others put under its element") {
    Rig rig(2);
    Id x = rig.node->create();
    rig.node->set(x, ss::Note{1, 1});
    rig.run(6);
    Id mine = rig.ip(1).create(x);
    rig.ip(1).set(mine, ss::Note{2, 2});
    rig.run(6);
    rig.node->set(x, Audience{sorted_list(*rig.node, {rig.viewer(1).v}), AudienceMode::Except});
    rig.run(6);
    REQUIRE(rig.ip(0).alive(mine));
    Id theirs = rig.ip(0).create(mine);
    rig.ip(0).set(theirs, ss::Note{3, 3});
    rig.run(10);
    REQUIRE(rig.node->alive(theirs));
    CHECK(!rig.ip(1).alive(theirs));
    rig.ip(1).set_parent(mine, Id{});
    rig.run(10);
    CHECK(rig.ip(1).alive(theirs));
    CHECK(rig.ip(1).parent(theirs) == mine);
}

TEST_CASE("visibility: catching up, an iPad gets the hidden ancestors its own element came to sit under while it was away") {
    Rig rig(2);
    Id hidden = rig.node->create();
    rig.node->set(hidden, ss::Note{1, 1});
    rig.node->set(hidden, Audience{sorted_list(*rig.node, {rig.viewer(1).v}), AudienceMode::Except});
    rig.run(6);
    REQUIRE(!rig.ip(1).alive(hidden));
    Id theirs = rig.ip(0).create();
    rig.ip(0).set(theirs, ss::Note{2, 2});
    rig.run(6);
    Id mine = rig.ip(1).create(theirs);
    rig.ip(1).set(mine, ss::Note{3, 3});
    rig.run(6);
    rig.cl(1).disconnect();
    rig.ip(0).set_parent(theirs, hidden);
    rig.run(6);
    rig.connect(1);
    rig.run(20);
    REQUIRE(rig.ip(1).alive(hidden));
    CHECK(rig.ip(1).parent(theirs) == hidden);
    CHECK(rig.ip(1).parent(mine) == theirs);
}

TEST_CASE("visibility: catching up, an iPad lets go of a hidden ancestor its own element stopped sitting under while it was away") {
    Rig rig(1);
    Id hidden = rig.node->create();
    rig.node->set(hidden, ss::Note{1, 1});
    rig.node->set(hidden, Audience{sorted_list(*rig.node, {rig.viewer(0).v}), AudienceMode::Except});
    Id middle = rig.node->create();
    rig.node->set(middle, ss::Note{2, 2});
    rig.run(6);
    REQUIRE(rig.ip(0).alive(middle));
    Id mine = rig.ip(0).create(middle);
    rig.ip(0).set(mine, ss::Note{3, 3});
    rig.run(6);
    rig.node->set_parent(middle, hidden);
    rig.run(10);
    REQUIRE(rig.ip(0).alive(hidden));
    rig.cl(0).disconnect();
    rig.node->set_parent(middle, Id{});
    rig.run(6);
    rig.connect(0);
    rig.run(20);
    CHECK(rig.ip(0).parent(middle) == Id{});
    CHECK(rig.ip(0).alive(mine));
    CHECK(!rig.ip(0).alive(hidden));
}
