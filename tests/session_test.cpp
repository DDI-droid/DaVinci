// The reliable session between the node and each iPad: numbering, epochs, merged outboxes, catch-up, lanes, payloads.
#include <random>

#include "session_rig.hpp"

namespace {
input::Input input_key(uint32_t code) {
    input::Input in;
    in.kind = input::Kind::Key;
    in.phase = input::Phase::Down;
    in.source = Id(1, 1);
    in.code = code;
    return in;
}
} // namespace

TEST_CASE("values: runs of zeros are left out and come back exactly") {
    std::mt19937 rng(7);
    for (int trial = 0; trial < 200; ++trial) {
        std::vector<std::byte> v(rng() % 300);
        for (size_t i = 0; i < v.size(); ++i) v[i] = (rng() % 4 == 0) ? std::byte(rng() % 256) : std::byte{0};
        Writer w;
        pack_value(w, v.data(), v.size(), 8);
        Reader r(w.buf());
        std::vector<std::byte> out;
        REQUIRE(unpack_value(r, v.size(), out));
        CHECK(out == v);
    }
    std::vector<std::byte> sparse(4096, std::byte{0});
    sparse[3] = std::byte{9};
    Writer w;
    pack_value(w, sparse.data(), sparse.size(), 8);
    CHECK(w.size() < 16);
    Reader r(w.buf());
    std::vector<std::byte> out;
    CHECK(!unpack_value(r, 4000, out));
}

TEST_CASE("session input: both directions deliver ordered records and preserve their source origin") {
    Rig rig(1);
    std::vector<input::Input> to_node, to_pad;
    const uint16_t device = rig.cl(0).device();
    rig.server->on_input = [&](World&, uint16_t from, const input::Input& in) {
        CHECK(from == device);
        to_node.push_back(in);
    };
    rig.cl(0).on_input = [&](World&, const input::Input& in) { to_pad.push_back(in); };

    input::Input a = input_key(10);
    a.origin_seq = 401;
    input::Input b = input_key(11);
    b.origin_device = 73;
    b.origin_seq = 902;
    REQUIRE(rig.cl(0).send_input(a));
    REQUIRE(rig.cl(0).send_input(b));

    input::Input c = input_key(20);
    c.origin_device = 0;
    c.origin_seq = 7001;
    input::Input d = input_key(21);
    d.origin_device = 88;
    d.origin_seq = 7002;
    REQUIRE(rig.server->send_input(device, c));
    REQUIRE(rig.server->send_input(device, d));
    rig.run(8);

    REQUIRE(to_node.size() == 2);
    CHECK(to_node[0].seq == 1);
    CHECK(to_node[1].seq == 2);
    CHECK(to_node[0].origin_device == device);
    CHECK(to_node[0].origin_seq == 401);
    CHECK(to_node[1].origin_device == device);
    CHECK(to_node[1].origin_seq == 902);
    REQUIRE(to_pad.size() == 2);
    CHECK(to_pad[0].seq == 1);
    CHECK(to_pad[1].seq == 2);
    CHECK(to_pad[0].origin_device == 0);
    CHECK(to_pad[0].origin_seq == 7001);
    CHECK(to_pad[1].origin_device == 88);
    CHECK(to_pad[1].origin_seq == 7002);
}

TEST_CASE("session input: lost batches resend after reconnect in either direction") {
    Rig rig(1);
    std::vector<input::Input> to_node, to_pad;
    const uint16_t device = rig.cl(0).device();
    rig.server->on_input = [&](World&, uint16_t, const input::Input& in) { to_node.push_back(in); };
    rig.cl(0).on_input = [&](World&, const input::Input& in) { to_pad.push_back(in); };

    rig.stats(0).lose_sends = true;
    REQUIRE(rig.cl(0).send_input(input_key(1)));
    rig.run(2);
    CHECK(to_node.empty());
    rig.cl(0).disconnect();
    rig.run(2);
    rig.connect(0);
    rig.run(8);
    REQUIRE(to_node.size() == 1);
    CHECK(to_node[0].seq == 1);

    rig.stats(0).lose_node_sends = true;
    REQUIRE(rig.server->send_input(device, input_key(2)));
    rig.run(2);
    CHECK(to_pad.empty());
    rig.cl(0).disconnect();
    rig.run(2);
    rig.connect(0);
    rig.run(8);
    REQUIRE(to_pad.size() == 1);
    CHECK(to_pad[0].seq == 1);
}

TEST_CASE("session input: Hello and Welcome applied marks suppress redelivery after a lost ack") {
    Rig rig(1);
    std::vector<input::Input> to_node, to_pad;
    const uint16_t device = rig.cl(0).device();
    rig.server->on_input = [&](World&, uint16_t, const input::Input& in) { to_node.push_back(in); };
    rig.cl(0).on_input = [&](World&, const input::Input& in) { to_pad.push_back(in); };

    rig.stats(0).lose_node_sends = true;
    REQUIRE(rig.cl(0).send_input(input_key(1)));
    rig.run(2);
    REQUIRE(to_node.size() == 1);
    rig.cl(0).disconnect();
    rig.run(2);
    rig.connect(0);
    rig.run(8);
    CHECK(to_node.size() == 1);

    rig.stats(0).lose_sends = true;
    REQUIRE(rig.server->send_input(device, input_key(2)));
    rig.run(2);
    REQUIRE(to_pad.size() == 1);
    rig.cl(0).disconnect();
    rig.run(2);
    rig.connect(0);
    rig.run(8);
    CHECK(to_pad.size() == 1);
}

TEST_CASE("session input: repeated batches are suppressed in both directions") {
    Rig rig(1);
    std::vector<input::Input> to_node, to_pad;
    const uint16_t device = rig.cl(0).device();
    rig.server->on_input = [&](World&, uint16_t, const input::Input& in) { to_node.push_back(in); };
    rig.cl(0).on_input = [&](World&, const input::Input& in) { to_pad.push_back(in); };

    rig.stats(0).duplicate_input_sends = true;
    REQUIRE(rig.cl(0).send_input(input_key(1)));
    rig.run(4);
    rig.stats(0).duplicate_input_sends = false;
    REQUIRE(to_node.size() == 1);

    rig.stats(0).duplicate_node_input_sends = true;
    REQUIRE(rig.server->send_input(device, input_key(2)));
    rig.run(4);
    rig.stats(0).duplicate_node_input_sends = false;
    REQUIRE(to_pad.size() == 1);
}

TEST_CASE("session input: input_backlog applies source backpressure until cumulative acks free both streams") {
    Timing t{60, 2, 2};
    t.input_backlog = 2 * sizeof(input::Input);
    Rig rig(1, t);
    std::vector<input::Input> to_node, to_pad;
    const uint16_t device = rig.cl(0).device();
    rig.server->on_input = [&](World&, uint16_t, const input::Input& in) { to_node.push_back(in); };
    rig.cl(0).on_input = [&](World&, const input::Input& in) { to_pad.push_back(in); };

    REQUIRE(rig.cl(0).send_input(input_key(1)));
    REQUIRE(rig.cl(0).send_input(input_key(2)));
    CHECK_FALSE(rig.cl(0).send_input(input_key(3)));
    REQUIRE(rig.server->send_input(device, input_key(11)));
    REQUIRE(rig.server->send_input(device, input_key(12)));
    CHECK_FALSE(rig.server->send_input(device, input_key(13)));
    rig.run(5);
    REQUIRE(to_node.size() == 2);
    REQUIRE(to_pad.size() == 2);
    CHECK(rig.cl(0).send_input(input_key(3)));
    CHECK(rig.server->send_input(device, input_key(13)));
    rig.run(5);
    CHECK(to_node.size() == 3);
    CHECK(to_pad.size() == 3);
}

TEST_CASE("session input: an absent consumer backpressures until it accepts the record") {
    Timing t{60, 2, 2};
    t.input_backlog = sizeof(input::Input);
    Rig rig(1, t);
    std::vector<input::Input> delivered;
    REQUIRE(rig.cl(0).send_input(input_key(7)));
    rig.run(3);
    CHECK_FALSE(rig.cl(0).send_input(input_key(8)));

    rig.server->on_input = [&](World&, uint16_t, const input::Input& in) { delivered.push_back(in); };
    rig.run(5);
    REQUIRE(delivered.size() == 1);
    CHECK(delivered[0].code == 7);
    CHECK(rig.cl(0).send_input(input_key(8)));
    rig.run(5);
    REQUIRE(delivered.size() == 2);
    CHECK(delivered[1].code == 8);
}

TEST_CASE("session input: an absent owner gets a not-delivered event, not a queued input") {
    Rig rig(2);
    Id source = rig.ip(0).create();
    Id target = rig.ip(1).create();
    rig.run(6);
    uint16_t origin = rig.cl(0).device();
    uint16_t owner = rig.cl(1).device();
    std::vector<input::InputNotDelivered> source_notices, node_notices;
    std::vector<input::Input> to_node, to_owner;
    rig.ip(0).on<input::InputNotDelivered>([&](World&, Id id, const input::InputNotDelivered& event) {
        if (id == source) source_notices.push_back(event);
    });
    rig.server->on_input = [&](World&, uint16_t, const input::Input& in) { to_node.push_back(in); };
    rig.cl(1).on_input = [&](World&, const input::Input& in) {
        if (in.kind != input::Kind::NotDelivered) to_owner.push_back(in);
    };

    rig.cl(1).disconnect();
    rig.run(3);
    input::Input remote = input_key(20);
    remote.source = source;
    remote.target = target;
    remote.origin_seq = 900;
    remote.step = 41;
    rig.stats(0).lose_node_sends = true;
    REQUIRE(rig.cl(0).send_input(remote));
    rig.run(2);
    CHECK(source_notices.empty());
    rig.cl(0).disconnect();
    rig.run(2);
    rig.connect(0);
    rig.run(10);
    CHECK(to_node.empty());
    REQUIRE(source_notices.size() == 1);
    CHECK(source_notices[0].origin_device == origin);
    CHECK(source_notices[0].origin_seq == 900);
    CHECK(source_notices[0].step == 41);
    CHECK(source_notices[0].source == source);
    CHECK(source_notices[0].target == target);

    Id node_source = rig.node->create();
    rig.node->on<input::InputNotDelivered>([&](World&, Id id, const input::InputNotDelivered& event) {
        if (id == node_source) node_notices.push_back(event);
    });
    input::Input local = input_key(21);
    local.source = node_source;
    local.target = target;
    local.origin_device = kNodeDevice;
    local.origin_seq = 901;
    CHECK_FALSE(rig.server->send_input(owner, local));
    rig.run(2);
    REQUIRE(node_notices.size() == 1);
    CHECK(node_notices[0].origin_device == kNodeDevice);
    CHECK(node_notices[0].origin_seq == 901);
    CHECK(node_notices[0].source == node_source);
    CHECK(node_notices[0].target == target);

    rig.connect(1);
    rig.run(8);
    CHECK(to_owner.empty());
}

TEST_CASE("session: a write batch that arrives twice is applied once; one from a replaced session is refused") {
    auto node = test_world(0, size_t(1) << 30);
    Server server(*node, 1, Timing{60, 2, 2});
    register_types(*node);
    RawDevice a(server, *node, 55);
    REQUIRE(a.device != 0);
    auto batch = [&](RawDevice& d, uint64_t epoch, uint64_t seq, Id id) {
        FrameWriter f;
        begin_batch(f, epoch, seq);
        create(f, id);
        end_batch(f);
        d.send(f);
        node->step();
    };
    Id x(a.device, 1), y(a.device, 2), z(a.device, 3);
    batch(a, a.epoch, 1, x);
    CHECK(node->alive(x));
    batch(a, a.epoch, 1, y);
    CHECK(!node->alive(y));
    batch(a, a.epoch, 2, y);
    CHECK(node->alive(y));

    RawDevice b(server, *node, 55);
    REQUIRE(b.device == a.device);
    CHECK(b.epoch == a.epoch + 1);
    batch(b, a.epoch, 3, z);
    CHECK(!node->alive(z));
    batch(b, b.epoch, 3, z);
    CHECK(node->alive(z));
}

TEST_CASE("session: a batch cut off by a dropped link is never half applied; it arrives whole after the reconnect") {
    auto node = test_world(0, size_t(1) << 30);
    Server server(*node, 1, Timing{60, 2, 2});
    register_types(*node);
    RawDevice a(server, *node, 56);
    Id x(a.device, 1), y(a.device, 2);
    FrameWriter part;
    begin_batch(part, a.epoch, 1);
    create(part, x);
    create(part, y);
    a.send(part);
    node->step();
    node->step();
    CHECK(!node->alive(x));
    CHECK(!node->alive(y));
    a.link->close();
    node->step();

    RawDevice b(server, *node, 56);
    FrameWriter whole;
    begin_batch(whole, b.epoch, 1);
    create(whole, x);
    create(whole, y);
    end_batch(whole);
    b.send(whole);
    node->step();
    CHECK(node->alive(x));
    CHECK(node->alive(y));
}

TEST_CASE("session: values carry their step; one older than what the element holds never overwrites it") {
    auto node = test_world(0, size_t(1) << 30);
    Server server(*node, 1, Timing{60, 2, 2});
    register_types(*node);
    TypeId note = node->type<ss::Note>();
    RawDevice a(server, *node, 57);
    REQUIRE(a.device != 0);
    Id x(a.device, 1);
    auto send = [&](auto&& build) {
        FrameWriter f;
        build(f);
        a.send(f);
        node->step();
    };
    send([&](FrameWriter& f) {
        begin_batch(f, a.epoch, 1);
        create(f, x);
        set_note(f, x, note, 1);
        end_batch(f);
    });
    REQUIRE(node->get<ss::Note>(x));
    REQUIRE(node->get<ss::Note>(x)->size == 1);
    send([&](FrameWriter& f) { live_note(f, a.epoch, (5 << 20) + 1, x, note, 2); });
    CHECK(node->get<ss::Note>(x)->size == 2);
    send([&](FrameWriter& f) {
        begin_batch(f, a.epoch, 3);
        set_note(f, x, note, 3);
        end_batch(f);
    });
    CHECK(node->get<ss::Note>(x)->size == 2);
    send([&](FrameWriter& f) { live_note(f, a.epoch, (4 << 20) + 1, x, note, 4); });
    CHECK(node->get<ss::Note>(x)->size == 2);
    send([&](FrameWriter& f) {
        begin_batch(f, a.epoch, 6);
        set_note(f, x, note, 6);
        end_batch(f);
    });
    CHECK(node->get<ss::Note>(x)->size == 6);
}

TEST_CASE("session: a routed write resent after its acknowledgement was lost is applied once") {
    Rig rig(1);
    Id n = rig.node->create();
    rig.node->set(n, ss::Note{1, 1});
    rig.node->set(n, open_access({Right::Change}));
    int decided = 0;
    rig.node->on_set<ss::Note>([&](World&, Id id, const ss::Note& v) { decided += id == n && v.size == 5; });
    rig.run(4);
    CHECK(rig.ip(0).set(n, ss::Note{5, 1}));
    rig.ip(0).step();
    rig.node->step();
    rig.cl(0).disconnect();
    rig.run(2);
    rig.connect(0);
    rig.run(8);
    CHECK(decided == 1);
    CHECK(rig.node->get<ss::Note>(n)->size == 5);
    CHECK(rig.cl(0).outbox() == 0);
}

TEST_CASE("session: a routed write the node resends after a reconnect is applied once by its owner") {
    Rig rig(2);
    Id e = rig.ip(0).create();
    rig.ip(0).set(e, ss::Note{1, 1});
    rig.ip(0).set(e, open_access({Right::Change}));
    rig.run(6);
    int decided = 0;
    rig.ip(0).on_set<ss::Note>([&](World&, Id id, const ss::Note& v) { decided += id == e && v.size == 7; });
    CHECK(rig.ip(1).set(e, ss::Note{7, 1}));
    rig.ip(1).step();
    rig.node->step();
    rig.stats(0).lose_sends = true;
    rig.ip(0).step();
    REQUIRE(decided == 1);
    rig.cl(0).disconnect();
    rig.run(2);
    rig.connect(0);
    rig.run(10);
    CHECK(decided == 1);
    CHECK(rig.node->get<ss::Note>(e)->size == 7);
}

TEST_CASE("session: offline edits keep one batch with the latest of each component; a create then delete sends nothing") {
    Rig rig(1, kQuiet);
    Id a = rig.ip(0).create();
    rig.ip(0).set(a, ss::Note{0, 1});
    rig.run(6);
    int creates_seen = 0;
    Id tmp;
    rig.node->on_add<ss::Note>([&](World&, Id id) { creates_seen += id == tmp; });
    rig.cl(0).disconnect();
    rig.run(2);
    for (int i = 1; i <= 100; ++i) {
        rig.ip(0).set(a, ss::Note{float(i), 1});
        rig.ip(0).step();
    }
    tmp = rig.ip(0).create();
    rig.ip(0).set(tmp, ss::Note{3, 3});
    rig.ip(0).step();
    rig.ip(0).destroy(tmp);
    rig.ip(0).step();
    CHECK(rig.cl(0).outbox() == 1);
    uint64_t before = rig.cl(0).bytes_sent();
    rig.connect(0);
    rig.run(6);
    CHECK(rig.node->get<ss::Note>(a)->size == 100);
    CHECK(!rig.node->alive(tmp));
    CHECK(creates_seen == 0);
    CHECK(rig.cl(0).bytes_sent() - before < 400);
}

TEST_CASE("session: a relaunched iPad sends its offline routed write once") {
    TempDir dir;
    Rig rig(0);
    std::string world_dir = dir.path + "/world", client_dir = dir.path + "/client";
    Id n = rig.node->create();
    rig.node->set(n, ss::Note{1, 1});
    rig.node->set(n, open_access({Right::Change}));
    int decided = 0;
    rig.node->on_set<ss::Note>([&](World&, Id id, const ss::Note& v) { decided += id == n && v.size == 9; });
    rig.add(client_dir);
    rig.run(6);
    REQUIRE(rig.cl(0).joined());
    auto saver = std::make_unique<save::Saver>(rig.ip(0), world_dir, 1);
    rig.cl(0).disconnect();
    rig.run(2);
    rig.ip(0).set(n, ss::Note{9, 1});
    rig.run(3);
    REQUIRE(rig.cl(0).outbox() == 1);
    saver->flush();
    rig.cl(0).flush_storage();
    saver.reset();
    rig.ipads[0].client.reset();
    rig.ipads[0].world.reset();

    save::Loaded l = save::load(world_dir, size_t(1) << 30);
    REQUIRE(l.world);
    rig.ipads[0].world = std::move(l.world);
    rig.ipads[0].client = std::make_unique<Client>(rig.ip(0), 3000, rig.timing, client_dir);
    CHECK(rig.cl(0).outbox() == 1);
    rig.connect(0);
    rig.run(10);
    CHECK(decided == 1);
    CHECK(rig.node->get<ss::Note>(n)->size == 9);
    CHECK(rig.cl(0).outbox() == 0);
    rig.cl(0).disconnect();
    rig.connect(0);
    rig.run(6);
    CHECK(decided == 1);
}

TEST_CASE("catch-up: a returning iPad gets only what changed while it was away; the hash backstop finds nothing to repair") {
    Rig rig(1);
    std::vector<Id> notes;
    for (int i = 0; i < 400; ++i) {
        notes.push_back(rig.node->create());
        rig.node->set(notes.back(), ss::Note{float(i), 1});
    }
    rig.run(8);
    REQUIRE(rig.ip(0).alive(notes[399]));
    rig.cl(0).disconnect();
    rig.run(2);
    rig.node->set(notes[1], ss::Note{-1, 1});
    rig.node->set(notes[2], ss::Note{-2, 1});
    rig.node->destroy(notes[3]);
    Id v0 = rig.viewer(0);
    set_audience(*rig.node, notes[4], AudienceMode::Except, std::span<const Id>(&v0, 1));
    Id fresh = rig.node->create();
    rig.node->set(fresh, ss::Note{1000, 1});
    rig.run(3);

    rig.connect(0);
    rig.run(6);
    uint64_t catch_up = rig.stats(0).received;
    CHECK(rig.ip(0).get<ss::Note>(notes[1])->size == -1);
    CHECK(rig.ip(0).get<ss::Note>(notes[2])->size == -2);
    CHECK(!rig.ip(0).alive(notes[3]));
    CHECK(!rig.ip(0).alive(notes[4]));
    CHECK(rig.ip(0).alive(fresh));
    CHECK(rig.ip(0).get<ss::Note>(notes[200])->size == 200);

    rig.add();
    rig.run(6);
    uint64_t snapshot = rig.stats(1).received;
    CHECK(catch_up * 3 < snapshot);

    rig.run(40);
    CHECK(rig.cl(0).repairs() == 0);
    CHECK(rig.cl(1).repairs() == 0);
    CHECK(rig.server->repairs() == 0);
}

TEST_CASE("catch-up: an iPad away longer than the node remembers deletes gets a full snapshot") {
    Timing t{60, 2, 2};
    t.catch_up_steps = 10;
    Rig rig(1, t);
    Id a = rig.node->create(), b = rig.node->create();
    rig.node->set(a, ss::Note{1, 1});
    rig.node->set(b, ss::Note{2, 1});
    rig.run(6);
    REQUIRE(rig.ip(0).alive(a));
    rig.cl(0).disconnect();
    rig.run(2);
    rig.node->destroy(a);
    rig.run(30);
    rig.connect(0);
    rig.run(6);
    CHECK(!rig.ip(0).alive(a));
    CHECK(rig.ip(0).alive(b));
}

TEST_CASE("lanes: a large payload goes in chunks behind each step's changes and resumes after a reconnect") {
    Timing t{60, 2, 2};
    t.bulk_budget = 64 << 10;
    t.pull_wait = 4;
    Rig rig(1, t);
    std::vector<uint32_t> big(512 << 10);
    for (size_t i = 0; i < big.size(); ++i) big[i] = uint32_t(i * 2654435761u);
    size_t bytes = big.size() * sizeof(uint32_t);
    Hash128 h = rig.ip(0).payloads().put(big.data(), bytes);
    Id pic = rig.ip(0).create(), n = rig.ip(0).create();
    rig.ip(0).set(pic, ss::Pic{h});
    rig.ip(0).set(n, ss::Note{1, 1});
    rig.run(3);
    REQUIRE(rig.node->alive(pic));
    CHECK(!rig.node->payloads().get(h));
    rig.ip(0).set(n, ss::Note{2, 1});
    rig.run(2);
    CHECK(rig.node->get<ss::Note>(n)->size == 2);
    CHECK(!rig.node->payloads().get(h));

    rig.run(20);
    rig.cl(0).disconnect();
    rig.run(1);
    uint64_t before = rig.cl(0).bytes_sent();
    rig.connect(0);
    for (int i = 0; i < 200 && !rig.node->payloads().get(h); ++i) rig.run(1);
    REQUIRE(rig.node->payloads().get(h));
    CHECK(std::memcmp(rig.node->payloads().get(h)->data(), big.data(), bytes) == 0);
    CHECK(rig.cl(0).bytes_sent() - before < bytes * 3 / 4);
}

TEST_CASE("lanes: one iPad's burst never holds back another iPad's routed write") {
    Timing t{60, 2, 2};
    t.apply_budget = 2000;
    Rig rig(2, t);
    std::vector<Id> targets;
    for (int i = 0; i < 60; ++i) {
        targets.push_back(rig.node->create());
        rig.node->set(targets.back(), ss::Note{0, 0});
        rig.node->set(targets.back(), open_access({Right::Change}));
    }
    Id m = rig.node->create();
    rig.node->set(m, ss::Note{0, 0});
    rig.node->set(m, open_access({Right::Change}));
    std::vector<uint16_t> order;
    rig.node->on_set<ss::Note>([&](World&, Id id, const ss::Note& v) {
        if (v.size > 0) order.push_back(id == m ? rig.cl(1).device() : rig.cl(0).device());
    });
    rig.run(4);
    for (Id t_id : targets) rig.ip(0).set(t_id, ss::Note{1, 1});
    rig.ip(1).set(m, ss::Note{2, 2});
    rig.ip(0).step();
    rig.ip(1).step();
    rig.node->step();
    auto first = std::find(order.begin(), order.end(), rig.cl(1).device());
    REQUIRE(first != order.end());
    CHECK(order.size() < 61);
    rig.run(10);
    CHECK(order.size() == 61);
    CHECK(rig.node->get<ss::Note>(targets.back())->size == 1);
}

TEST_CASE("values: a fixed array goes by its used part") {
    Rig rig(1, kQuiet);
    Id p = rig.ip(0).create();
    ss::Path path{};
    path.count = 3;
    for (int i = 0; i < 6; ++i) path.pts[i] = float(i + 1);
    uint64_t before = rig.cl(0).bytes_sent();
    rig.ip(0).set(p, path);
    rig.run(3);
    CHECK(rig.cl(0).bytes_sent() - before < 300);
    const ss::Path* got = rig.node->get<ss::Path>(p);
    REQUIRE(got);
    CHECK(got->count == 3);
    CHECK(got->pts[5] == 6);
    CHECK(got->pts[6] == 0);
}

TEST_CASE("payloads: a grown payload goes as only its new bytes, up to the node and on to another iPad") {
    Rig rig(2, kQuiet);
    std::vector<float> list(10000);
    for (size_t i = 0; i < list.size(); ++i) list[i] = float(i);
    Hash128 h1 = rig.ip(0).payloads().put(list.data(), list.size() * sizeof(float));
    Id s = rig.ip(0).create();
    rig.ip(0).set(s, ss::Outline{h1});
    rig.run(8);
    REQUIRE(rig.node->payloads().get(h1));
    REQUIRE(rig.ip(1).payloads().get(h1));
    for (int i = 0; i < 1000; ++i) list.push_back(float(-i));
    Hash128 h2 = rig.ip(0).payloads().put(list.data(), list.size() * sizeof(float));
    uint64_t up = rig.cl(0).bytes_sent(), down = rig.stats(1).received;
    rig.ip(0).set(s, ss::Outline{h2});
    rig.run(8);
    REQUIRE(rig.node->payloads().get(h2));
    REQUIRE(rig.ip(1).payloads().get(h2));
    CHECK(rig.node->payloads().get(h2)->size() == list.size() * sizeof(float));
    CHECK(rig.cl(0).bytes_sent() - up < 6000);
    CHECK(rig.stats(1).received - down < 6000);
}

TEST_CASE("durable: the node acknowledges batches and messages only once they are on disk") {
    TempDir dir;
    Rig rig(1);
    Id n = rig.node->create();
    rig.node->set(n, ss::Note{1, 1});
    rig.node->set(n, open_access({Right::Change}));
    save::Config cfg;
    cfg.sync_every = 100000;
    auto saver = std::make_unique<save::Saver>(*rig.node, dir.path, 42, cfg);
    rig.run(4);
    Id mine = rig.ip(0).create();
    rig.ip(0).set(mine, ss::Note{2, 2});
    rig.ip(0).set(n, ss::Note{3, 3});
    rig.run(10);
    CHECK(rig.node->alive(mine));
    CHECK(rig.node->get<ss::Note>(n)->size == 3);
    CHECK(rig.cl(0).outbox() == 2);
    saver->flush();
    rig.run(3);
    CHECK(rig.cl(0).outbox() == 0);
}

TEST_CASE("pipeline: under a small budget every element still goes, the longest-waiting first") {
    Timing t{60, 1, 100000};
    t.frame_budget = 200;
    Rig rig(1, t);
    std::vector<Id> early, late;
    for (int i = 0; i < 40; ++i) {
        early.push_back(rig.node->create());
        rig.node->set(early.back(), ss::Note{0, 0});
    }
    for (int i = 0; i < 10; ++i) {
        late.push_back(rig.node->create());
        rig.node->set(late.back(), ss::Note{0, 0});
    }
    rig.run(30);
    REQUIRE(rig.ip(0).alive(late.back()));
    for (Id e : early) rig.node->set(e, ss::Note{1, 1});
    rig.run(1);
    for (Id e : late) rig.node->set(e, ss::Note{1, 1});
    auto arrived = [&](const std::vector<Id>& ids) {
        size_t n = 0;
        for (Id e : ids) n += rig.ip(0).get<ss::Note>(e)->size == 1;
        return n;
    };
    CHECK(arrived(early) < early.size());
    bool late_before_early = false;
    for (int i = 0; i < 40 && arrived(late) < late.size(); ++i) {
        rig.run(1);
        late_before_early |= arrived(late) > 0 && arrived(early) < early.size();
    }
    CHECK(arrived(early) == early.size());
    CHECK(arrived(late) == late.size());
    CHECK(!late_before_early);
}
