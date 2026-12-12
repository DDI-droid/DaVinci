#include <doctest/doctest.h>

#include <cstring>
#include <map>
#include <random>
#include <set>

#include "davinci/hid.hpp"
#include "davinci/input.hpp"
#include "davinci/lib/input_device.hpp"
#include "davinci/lib/picking.hpp"
#include "davinci/lib/interact.hpp"
#include "davinci/payloads.hpp"
#include "davinci/lib/order.hpp"
#include "davinci/render/renderer.hpp"
#include "davinci/spatial.hpp"
#include "input_rig.hpp"

using namespace dv;
using namespace dv::input;

namespace it {
struct ProbeA {};
struct ProbeB {};
} // namespace it
DV_TAG(it::ProbeA)
DV_SPARSE(it::ProbeA)
DV_TAG(it::ProbeB)
DV_SPARSE(it::ProbeB)

namespace {

using namespace input_rig;

bool same_input(const Input& a, const Input& b) {
    return a.seq == b.seq && a.origin_device == b.origin_device && a.origin_seq == b.origin_seq && a.step == b.step && a.time_ns == b.time_ns &&
           a.of == b.of && a.target == b.target && a.source == b.source &&
           a.at.x == b.at.x && a.at.y == b.at.y && a.screen.x == b.screen.x && a.screen.y == b.screen.y && a.delta.x == b.delta.x &&
           a.delta.y == b.delta.y && a.pressure == b.pressure && a.altitude == b.altitude && a.azimuth == b.azimuth && a.roll == b.roll &&
           a.pointer == b.pointer && a.code == b.code && a.mods == b.mods && a.kind == b.kind && a.phase == b.phase && a.flags == b.flags &&
           a.text_len == b.text_len && std::memcmp(a.text, b.text, sizeof(a.text)) == 0 && std::memcmp(a.pad, b.pad, sizeof(a.pad)) == 0;
}

// A device that draws nothing: the tests need only the renderer's drawing order.
struct NoDevice : render::Device {
    uint32_t features() const override { return 0; }
    render::Limits limits() const override { return {}; }
    render::Code code() const override { return render::Code::Spirv; }
    bool clip_y_down() const override { return true; }
    uint64_t binding_alignment() const override { return 1; }
    render::DeviceHandle create_buffer(const render::BufferInfo&) override { return render::kNoHandle; }
    render::DeviceHandle create_texture(const render::TextureInfo&) override { return render::kNoHandle; }
    render::DeviceHandle create_sampler(const render::SamplerInfo&) override { return render::kNoHandle; }
    render::DeviceHandle create_pipeline(const render::PipelineInfo&, std::string*) override { return render::kNoHandle; }
    void destroy(render::DeviceHandle) override {}
    void write_buffer(render::DeviceHandle, uint64_t, std::span<const std::byte>) override {}
    void zero_buffer(render::DeviceHandle) override {}
    void write_texture(render::DeviceHandle, std::span<const std::byte>) override {}
    void begin_render_pass(const render::RenderPassInfo&) override {}
    void end_render_pass() override {}
    void execute(const render::Call&) override {}
    bool submit(std::string*) override { return true; }
    bool read_texture(render::DeviceHandle, std::vector<std::byte>&) override { return false; }
    bool read_buffer(render::DeviceHandle, uint64_t, uint64_t, std::vector<std::byte>&) override { return false; }
};

// A recognizer whose choices the test makes; it logs wins and losses.
struct Probe : Recognizer {
    std::string name;
    GestureKind k = GestureKind::Custom;
    uint32_t waits = 0;
    bool cancel_raw = true;
    bool beside = false;
    std::vector<std::string>* log = nullptr;
    std::function<void(Probe&, const Input&)> on_event;
    std::vector<Input> seen;
    GestureKind kind() const override { return k; }
    bool admit(const Input&) override { return true; }
    void event(const Input& in) override {
        seen.push_back(in);
        if (on_event) on_event(*this, in);
    }
    void won(PointerId) override { log->push_back(name + " won"); }
    void lost(PointerId) override { log->push_back(name + " lost"); }
    uint32_t waits_for() const override { return waits; }
    bool cancels_raw() const override { return cancel_raw; }
    bool alongside() const override { return beside; }
    using Recognizer::accept;
    using Recognizer::hold;
    using Recognizer::reject;
    using Recognizer::release;
};

template <class Tag> Router::Factory probe(std::vector<std::string>& log, std::string name, std::function<void(Probe&)> setup = {}) {
    return [&log, name, setup](Router&, Handle) {
        auto p = std::make_unique<Probe>();
        p->name = name;
        p->log = &log;
        if (setup) setup(*p);
        return std::unique_ptr<Recognizer>(std::move(p));
    };
}

template <class T> Router::TypeGetter type_of() {
    return [](World& w) { return w.type<T>(); };
}

} // namespace

namespace {

std::vector<Input> all_of(const Stream& s) {
    std::span<const Input> kept = s.after(0);
    return {kept.begin(), kept.end()};
}

Input motion(float dx, float dy) {
    Input m;
    m.kind = Kind::Motion;
    m.source = source_id(Source::Trackpad);
    m.delta = {dx, dy};
    return m;
}

} // namespace

TEST_CASE("input source category is read from its source part") {
    Rig r;
    std::optional<Source> pencil = source_category(*r.w, source_id(Source::Pencil));
    REQUIRE(pencil);
    CHECK(*pencil == Source::Pencil);
    Id not_source = r.box(10, 10, 10, 10);
    REQUIRE(r.w->set(not_source, InputCategory{Source::Finger}));
    CHECK_FALSE(source_category(*r.w, not_source));
    Id invalid = source_id(Source::Keyboard, 1);
    REQUIRE(r.w->create_with_id(invalid, r.device));
    REQUIRE(r.w->add<InputSource>(invalid));
    REQUIRE(r.w->set(invalid, InputCategory{Source(255)}));
    CHECK_FALSE(source_category(*r.w, invalid));
}

TEST_CASE("routing: a source without a valid category is dropped before hooks") {
    Rig r;
    r.bind(Source::Finger, InputBindingTarget::UnderPointer);
    r.raw_input(r.root);
    int intercepted = 0;
    r.router->hook(Hook::Intercept, "count", [&](World&, const Input&) {
        ++intercepted;
        return Flow::Pass;
    });
    Id source = source_id(Source::Finger, 1);
    REQUIRE(r.w->create_with_id(source, r.device));
    REQUIRE(r.w->add<InputSource>(source));
    REQUIRE(r.w->set(source, InputCategory{Source(255)}));
    r.bind(source, InputBindingTarget::UnderPointer);
    r.feed(pointer(1, Phase::Down, 1, 1, Source::Finger));
    Input in = pointer(2, Phase::Down, 1, 1, Source::Finger);
    in.source = source;
    r.feed(in);
    CHECK(intercepted == 1);
    CHECK(r.raw.size() == 1);
}

TEST_CASE("input stream: every contact sample and key is kept, numbered in order") {
    Stream s;
    for (int i = 0; i < 5; ++i) s.push(pointer(1, Phase::Move, i, i, Source::Pencil));
    s.push(key(4, Phase::Down));
    s.push(key(4, Phase::Up));
    auto out = all_of(s);
    REQUIRE(out.size() == 7);
    for (size_t i = 0; i < out.size(); ++i) CHECK(out[i].seq == i + 1);
    CHECK(out[4].at.x == 4);
    CHECK(s.first() == 1);
    CHECK(s.last() == 7);
}

TEST_CASE("input stream: source origin survives stream re-sequencing") {
    Stream source;
    Input from_source = key(10, Phase::Down);
    from_source.seq = 40;
    CHECK(source.push(from_source) == 1);
    CHECK(source.after(0).back().origin_seq == 40);

    Input locally_numbered = motion(1, 0);
    CHECK(source.push(locally_numbered) == 2);
    CHECK(source.after(0).back().origin_seq == 2);

    Input forwarded = motion(2, 0);
    forwarded.origin_device = 7;
    forwarded.origin_seq = 900;
    CHECK(source.push(forwarded) == 3);
    Input received = source.after(0).back();

    Stream downstream;
    downstream.push(key(20, Phase::Down));
    downstream.push(key(21, Phase::Down));
    downstream.push(key(22, Phase::Down));
    CHECK(received.seq == 3);
    CHECK(downstream.push(received) == 4);
    const Input& resequenced = downstream.after(0).back();
    CHECK(resequenced.seq == 4);
    CHECK(resequenced.origin_device == 7);
    CHECK(resequenced.origin_seq == 900);
}

TEST_CASE("input stream: hover and axis positions merge to the latest and motion sums, only back to back; drags never merge") {
    Stream s;
    s.push(pointer(1, Phase::Hover, 1, 1, Source::Pencil));
    s.push(pointer(1, Phase::Hover, 2, 2, Source::Pencil));
    s.push(pointer(1, Phase::Hover, 3, 3, Source::Pencil));
    s.push(motion(1, 2));
    s.push(motion(1, 2));
    s.push(key(9, Phase::Down));
    s.push(motion(1, 2));
    s.push(pointer(2, Phase::Move, 5, 5, Source::Trackpad));
    s.push(pointer(2, Phase::Move, 6, 6, Source::Trackpad));
    auto out = all_of(s);
    REQUIRE(out.size() == 6);
    CHECK(out[0].at.x == 3);
    CHECK(out[1].delta.x == 2);
    CHECK(out[1].delta.y == 4);
    CHECK(out[2].kind == Kind::Key);
    CHECK(out[3].delta.x == 1);
    CHECK(out[4].at.x == 5);
    CHECK(out[5].at.x == 6);
    for (size_t i = 0; i < out.size(); ++i) CHECK(out[i].seq == i + 1);
}

TEST_CASE("input stream: overflowing summed motion stays as finite records") {
    Stream s;
    s.push(motion(3.0e38f, 0));
    s.push(motion(3.0e38f, 0));
    auto out = all_of(s);
    REQUIRE(out.size() == 2);
    CHECK(valid(out[0]));
    CHECK(valid(out[1]));
}

TEST_CASE("input stream: different parts of the same category never merge") {
    Stream s;
    Input first = pointer(1, Phase::Hover, 1, 1, Source::Trackpad);
    Input second = first;
    second.source = source_id(Source::Trackpad, 1);
    second.at = {2, 2};
    s.push(first);
    s.push(second);
    CHECK(all_of(s).size() == 2);
}

TEST_CASE("input stream: records from different origins never merge") {
    Stream s;
    Input first = pointer(1, Phase::Hover, 1, 1, Source::Trackpad);
    first.origin_device = 4;
    first.origin_seq = 101;
    Input second = first;
    second.origin_device = 5;
    second.origin_seq = 201;
    second.at = {2, 2};
    s.push(first);
    s.push(second);
    auto out = all_of(s);
    REQUIRE(out.size() == 2);
    CHECK(out[0].origin_device == 4);
    CHECK(out[0].origin_seq == 101);
    CHECK(out[1].origin_device == 5);
    CHECK(out[1].origin_seq == 201);
}

TEST_CASE("input stream: finger contacts and estimated samples never merge") {
    Stream s;
    s.push(pointer(1, Phase::Move, 1, 1));
    s.push(pointer(1, Phase::Move, 2, 2));
    Input est = pointer(3, Phase::Hover, 1, 1, Source::Pencil);
    est.flags = kEstimated;
    s.push(est);
    s.push(est);
    CHECK(all_of(s).size() == 4);
}

TEST_CASE("input stream: Pencil, text, transitions and notices never merge") {
    Stream s;
    Input pencil = pointer(1, Phase::Move, 1, 1, Source::Pencil);
    Input pencil_next = pencil;
    pencil_next.at = {2, 2};
    s.push(pencil);
    s.push(pencil_next);

    Input text = key(0, Phase::Down);
    text.kind = Kind::Text;
    text.text_len = 1;
    text.text[0] = 'a';
    Input text_next = text;
    text_next.text[0] = 'b';
    s.push(text);
    s.push(text_next);
    s.push(key(4, Phase::Down));
    s.push(key(4, Phase::Up));

    Input notice = key(0, Phase::Down);
    notice.kind = Kind::NotDelivered;
    notice.origin_seq = 10;
    Input notice_next = notice;
    notice_next.origin_seq = 11;
    s.push(notice);
    s.push(notice_next);
    CHECK(all_of(s).size() == 8);
}

TEST_CASE("input stream: a record that went out never changes; acks free records; after() resends from the node's mark") {
    Stream s;
    s.push(motion(1, 0));
    s.push(motion(1, 0));
    s.sent(s.last());
    CHECK(s.push(motion(1, 0)) == 2);
    CHECK(s.after(0)[0].delta.x == 2);
    CHECK(s.after(1)[0].delta.x == 1);
    CHECK(s.push(motion(1, 0)) == 2);
    CHECK(s.after(1)[0].delta.x == 2);
    for (int i = 0; i < 3; ++i) s.push(key(uint32_t(10 + i), Phase::Down));
    CHECK(s.last() == 5);
    s.ack(3);
    CHECK(s.first() == 4);
    CHECK(s.after(0).size() == 2);
    CHECK(s.after(4).size() == 1);
    CHECK(s.after(4)[0].seq == 5);
    CHECK(s.after(5).empty());
    s.ack(5);
    CHECK(s.after(0).empty());
    CHECK(s.first() > s.last());
}

TEST_CASE("input stream: backpressure refuses an unmergeable record and retries after ack, but permits a merge at capacity") {
    Stream s;
    const size_t cap = sizeof(Input);
    CHECK(s.pending_bytes() == 0);
    REQUIRE(s.try_push(motion(1, 0), cap));
    CHECK(s.pending_bytes() == cap);
    REQUIRE(s.try_push(motion(2, 0), cap));
    CHECK(s.pending_bytes() == cap);
    REQUIRE(s.after(0).size() == 1);
    CHECK(s.after(0)[0].delta.x == 3);
    CHECK(s.after(0)[0].origin_seq == 1);

    CHECK_FALSE(s.try_push(key(5, Phase::Down), cap));
    CHECK(s.last() == 1);
    CHECK(s.pending_bytes() == cap);
    CHECK(s.after(0)[0].delta.x == 3);

    s.ack(1);
    CHECK(s.pending_bytes() == 0);
    REQUIRE(s.try_push(key(5, Phase::Down), cap));
    CHECK(s.last() == 2);
    CHECK(s.pending_bytes() == cap);
}

TEST_CASE("input stream: a fresh stream numbers above the node's mark at its first Welcome; later Welcomes ack") {
    Stream s;
    s.push(key(1, Phase::Down));
    s.push(key(1, Phase::Up));
    s.welcomed(100);
    CHECK(s.first() == 101);
    CHECK(s.after(100)[1].seq == 102);
    CHECK(s.push(key(2, Phase::Down)) == 103);
    s.sent(103);
    s.welcomed(101);
    CHECK(s.first() == 102);
    CHECK(s.after(0).size() == 2);
}

TEST_CASE("input stream: a restarted receiver gets retained records renumbered without changing their origins") {
    Stream s;
    Input first = key(1, Phase::Down);
    first.origin_device = 7;
    first.origin_seq = 401;
    Input second = key(1, Phase::Up);
    second.origin_device = 7;
    second.origin_seq = 402;
    CHECK(s.push(first) == 1);
    CHECK(s.push(second) == 2);
    s.sent(2);

    s.rebase(0);
    auto resent = all_of(s);
    REQUIRE(resent.size() == 2);
    CHECK(resent[0].seq == 1);
    CHECK(resent[1].seq == 2);
    CHECK(resent[0].origin_device == 7);
    CHECK(resent[0].origin_seq == 401);
    CHECK(resent[1].origin_seq == 402);
    CHECK(s.push(key(2, Phase::Down)) == 3);
}

TEST_CASE("input stream: input batches fit their byte limit without splitting a record") {
    std::vector<Input> records;
    for (uint64_t seq = 1; seq <= 10; ++seq) {
        Input in = key(uint32_t(seq), Phase::Down);
        in.seq = seq;
        in.origin_device = 4;
        in.origin_seq = 100 + seq;
        records.push_back(in);
    }
    Writer w;
    size_t count = encode_prefix(w, records, 32);
    REQUIRE(count > 0);
    CHECK(count < records.size());
    CHECK(w.size() <= 32);
    Writer next;
    encode(next, std::span<const Input>(records).first(count + 1));
    CHECK(next.size() > 32);
    Reader r(w.buf());
    std::vector<Input> decoded;
    REQUIRE(decode(r, decoded));
    CHECK(decoded.size() == count);
}

TEST_CASE("input stream: records cross the wire unchanged, and bad bytes are refused") {
    std::vector<Input> in;
    Input a = pointer(7, Phase::Down, 1.5, -2.25, Source::Pencil);
    a.seq = 10;
    a.origin_device = 4;
    a.origin_seq = 401;
    a.step = 99;
    a.time_ns = 123456789;
    a.pressure = 0.5f;
    a.altitude = 1.1f;
    a.azimuth = 0.3f;
    a.roll = 0.2f;
    a.target = Id(3, 44);
    a.flags = kEstimated;
    in.push_back(a);
    Input t;
    t.kind = Kind::Text;
    t.source = source_id(Source::Keyboard);
    t.seq = 11;
    t.origin_device = 9;
    t.origin_seq = 901;
    t.step = 99;
    t.text_len = 5;
    std::memcpy(t.text, "hello", 5);
    t.mods = 3;
    in.push_back(t);
    Input t2 = t;
    t2.seq = 12;
    t2.origin_seq = 902;
    t2.text[0] = 'H';
    in.push_back(t2);
    Input st;
    st.kind = Kind::Settle;
    st.source = a.source;
    st.seq = 13;
    st.origin_device = 0;
    st.origin_seq = 130;
    st.of = 10;
    st.pressure = 0.75f;
    in.push_back(st);
    Writer w;
    encode(w, in);
    Reader r(w.buf());
    std::vector<Input> out;
    REQUIRE(decode(r, out));
    REQUIRE(out.size() == 4);
    for (size_t i = 0; i < 4; ++i) CHECK(same_input(out[i], in[i]));
    CHECK(out[0].source == a.source);
    CHECK(out[1].source == t.source);
    CHECK(out[2].source == t.source);
    Writer bad;
    bad.var(1);
    bad.var(1u << 19);
    Reader rb(bad.buf());
    std::vector<Input> none;
    CHECK_FALSE(decode(rb, none));
    Reader cut(w.buf().data(), w.buf().size() - 3);
    CHECK_FALSE(decode(cut, none));
}

TEST_CASE("input stream: overflowing varints are rejected instead of wrapping into valid fields") {
    Writer w;
    w.var(1);
    w.var((1u << 0) | (1u << 16) | (1u << 17) | (1u << 18));
    w.u8(uint8_t(Kind::Key));
    w.u8(uint8_t(Phase::Down));
    w.u8(0);
    w.var(2);
    for (int i = 0; i < 9; ++i) w.u8(0x80);
    w.u8(0x02);
    w.var(1);
    w.id(source_id(Source::Keyboard));
    Reader r(w.buf());
    std::vector<Input> out;
    CHECK_FALSE(decode(r, out));
    CHECK(out.empty());
}

TEST_CASE("input stream: the receiver applies each number once and in order, refusing duplicates and gaps") {
    Receiver rx;
    Input a;
    CHECK(rx.accept(1, a));
    CHECK_FALSE(rx.accept(1, a));
    CHECK_FALSE(rx.accept(3, a));
    CHECK(rx.accept(2, a));
    CHECK(rx.accept(3, a));
    CHECK_FALSE(rx.accept(2, a));
    CHECK(rx.applied() == 3);
}

TEST_CASE("input stream: a peer's NaN or infinity, unknown or predicted flags, or oversized codes are refused whole") {
    auto bytes = [](Input in) {
        Writer w;
        Input ok = pointer(1, Phase::Move, 1, 1);
        ok.seq = 1;
        ok.origin_seq = 1;
        in.seq = 2;
        in.origin_seq = 2;
        std::vector<Input> two{ok, in};
        encode(w, two);
        return w.buf();
    };
    auto refused = [&](Input in) {
        std::vector<std::byte> b = bytes(in);
        Reader r(b);
        std::vector<Input> out;
        bool ok = decode(r, out);
        return !ok && out.empty();
    };
    Input nan = pointer(2, Phase::Move, std::nan(""), 1);
    CHECK(refused(nan));
    Input inf = pointer(2, Phase::Move, 1, 1);
    inf.pressure = INFINITY;
    CHECK(refused(inf));
    Input predicted = pointer(2, Phase::Move, 1, 1);
    predicted.flags = kPredicted;
    CHECK(refused(predicted));
    Input source_less = pointer(2, Phase::Move, 1, 1);
    source_less.source = {};
    CHECK(refused(source_less));
    Input unknown = pointer(2, Phase::Move, 1, 1);
    unknown.flags = 0x80;
    CHECK(refused(unknown));

    Input big = pointer((PointerId(1) << 32) + 5, Phase::Down, 1, 1);
    std::vector<std::byte> b = bytes(big);
    Reader r(b);
    std::vector<Input> out;
    REQUIRE(decode(r, out));
    CHECK(out[1].pointer == (PointerId(1) << 32) + 5);

    Writer w;
    w.var(1);
    w.var((1u << 13) | (1u << 16));
    w.u8(uint8_t(Kind::Key));
    w.u8(uint8_t(Phase::Down));
    w.u8(0);
    w.var(uint64_t(1) << 40);
    w.id(source_id(Source::Keyboard));
    Reader rc(w.buf());
    std::vector<Input> none;
    CHECK_FALSE(decode(rc, none));

    Writer origin;
    origin.var(1);
    origin.var((1u << 17) | (1u << 16));
    origin.u8(uint8_t(Kind::Key));
    origin.u8(uint8_t(Phase::Down));
    origin.u8(0);
    origin.var(uint64_t(1) << 16);
    origin.id(source_id(Source::Keyboard));
    Reader ro(origin.buf());
    CHECK_FALSE(decode(ro, none));
}

TEST_CASE("input stream: a delivered record is an Input event on its target") {
    auto w = test_world(0, size_t(1) << 30);
    register_types(*w);
    Id e = w->create();
    std::vector<Id> got;
    w->on<Input>([&](World&, Id id, const Input&) { got.push_back(id); });
    Input in = pointer(1, Phase::Down, 0, 0);
    in.target = e;
    CHECK(deliver(*w, in));
    w->dispatch();
    CHECK(got == std::vector<Id>{e});
    w->destroy(e);
    CHECK_FALSE(deliver(*w, in));
}

TEST_CASE("spatial index: queries match a brute force check through inserts, moves, removals and rebuilds") {
    SpatialIndex index;
    std::mt19937 rng(7);
    std::uniform_real_distribution<double> pos(-1000, 1000), size(0, 50);
    std::map<uint64_t, Box2> truth;
    auto random_box = [&] {
        double x = pos(rng), y = pos(rng);
        return Box2{{x, y}, {x + size(rng), y + size(rng)}};
    };
    for (int round = 0; round < 4000; ++round) {
        uint64_t id = 1 + rng() % 600;
        int op = int(rng() % 10);
        if (op < 6) {
            Box2 b = random_box();
            if (truth.count(id) && op < 3) {
                Box2 old = truth[id];
                double dx = size(rng) / 10;
                b = {{old.min.x + dx, old.min.y}, {old.max.x + dx, old.max.y}};
            }
            index.place(Handle{Id(id), uint32_t(id)}, b);
            truth[id] = b;
        } else if (op < 9) {
            index.remove(Id(id));
            truth.erase(id);
        } else if (round % 500 == 0) {
            index.rebuild();
        }
        if (round % 97 == 0) REQUIRE(index.valid());
        Box2 q = random_box();
        std::set<uint64_t> found;
        size_t wrong = 0;
        index.query(q, [&](Handle h) {
            found.insert(h.id.v);
            wrong += h.slot != uint32_t(h.id.v) || !truth.count(h.id.v);
        });
        for (auto& [k, b] : truth) wrong += b.overlaps(q) && !found.count(k);
        REQUIRE(wrong == 0);
    }
    CHECK(index.size() == truth.size());
    index.rebuild();
    CHECK(index.valid());
    CHECK(index.height() < 40);
}

TEST_CASE("spatial index: a bulk rebuild of many boxes stays shallow and exact") {
    SpatialIndex index;
    for (uint64_t i = 1; i <= 20000; ++i) {
        double x = double(i % 200) * 10, y = double(i / 200) * 10;
        index.place(Handle{Id(i), 0}, {{x, y}, {x + 5, y + 5}});
    }
    index.rebuild();
    CHECK(index.valid());
    CHECK(index.height() <= 16);
    size_t n = 0;
    index.query(Box2::around({52, 52}, 1), [&](Handle) { ++n; });
    CHECK(n == 1);
}

TEST_CASE("picking: front to back is the draw order: higher layer first, then the later id") {
    Rig r;
    Id low = r.box(0, 0, 100, 100);
    Id high = r.box(0, 0, 100, 100, {}, 1);
    r.box(10, 10, 20, 20, low);
    r.box(0, 0, 100, 100);
    r.settle();
    CHECK(r.hit(15, 15) == std::vector<Id>{high});
}

TEST_CASE("picking: the element the renderer draws on top is the one hit, by layer, order key and id") {
    Rig r;
    constexpr int kElements = 12, kLayers = 3;
    for (int i = 0; i < kElements; ++i) {
        Id e = r.box(i * 7, i % 2 * 5, 40, 40, {}, (i * 5) % kLayers);
        r.w->set(e, RenderDescription{});
        Placement p = *r.w->get<Placement>(e);
        order::set_key(p, order::Key(kElements - i) * order::kStep);
        r.w->set(e, p);
    }
    r.settle();
    NoDevice device;
    render::Renderer renderer(*r.w, device, r.lib.order());
    render::ViewParams view;
    view.camera = {60, 20, 0};
    view.screen = {800, 600};
    std::vector<Id> drawn = renderer.visible(view);
    REQUIRE(drawn.size() == kElements);
    for (double x = 2; x < 120; x += 9) {
        Vec2d p{x, 20};
        Id top;
        for (Id e : drawn) {
            const WorldPlacement* at = r.w->get<WorldPlacement>(e);
            if (p.x >= at->bmin.x && p.x <= at->bmax.x && p.y >= at->bmin.y && p.y <= at->bmax.y) top = e;
        }
        std::vector<Id> hits = r.hit(p.x, p.y);
        CHECK(hits == (top ? std::vector<Id>{top} : std::vector<Id>{}));
    }
}

TEST_CASE("picking: only the frontmost hit is chosen; unhandled input bubbles through parents, never sideways") {
    Rig r;
    Id under = r.box(0, 0, 100, 100);
    Id front = r.box(0, 0, 100, 100, {}, 1);
    r.raw_input(under);
    r.raw_input(r.root);
    r.settle();
    CHECK(r.hit(5, 5) == std::vector<Id>{front});
    r.feed(pointer(1, Phase::Down, 5, 5));
    r.feed(pointer(1, Phase::Up, 5, 5));
    CHECK(r.raw_phases(r.root) == std::vector<Phase>{Phase::Down, Phase::Up});
    CHECK(r.raw_phases(under).empty());
}

TEST_CASE("picking: box, outline and opaque pixel modes in the element's own rotated and scaled space") {
    Rig r;
    std::vector<ink::Sample> line;
    for (int i = 0; i <= 50; ++i) line.push_back({float(i * 4), float(i * 4), 0.5f, float(i) * 4});
    Placement at;
    at.pos = {1000, 0, 0};
    Id stroke = ink::create(*r.w, line, ink::Brush{}, {}, at, r.root);
    r.settle();
    r.settle();
    CHECK(r.hit(1100, 100) == std::vector<Id>{stroke});
    CHECK(r.hit(1190, 10).empty());
    r.hit_shape(stroke, HitShapeKind::Box);
    r.settle();
    CHECK(r.hit(1190, 10) == std::vector<Id>{stroke});

    Id rotated = r.box(0, 0, 100, 10);
    Placement p = *r.w->get<Placement>(rotated);
    p.rot = {0, 0, std::sin(float(M_PI) / 4), std::cos(float(M_PI) / 4)};
    p.scale = {2, 2, 1};
    r.w->set(rotated, p);
    r.settle();
    CHECK(r.hit(-5, 100) == std::vector<Id>{rotated});
    CHECK(r.hit(100, 5).empty());

    Id sprite = r.box(500, 0, 100, 100);
    r.hit_shape(sprite, HitShapeKind::OpaquePixels, {}, 0.5f);
    r.w->add<it::ProbeA>(sprite);
    r.lib.picking().alpha_of(type_of<it::ProbeA>(), [](World&, Id, Vec2 local) { return local.x < 50 ? 1.f : 0.f; });
    r.settle();
    CHECK(r.hit(510, 50) == std::vector<Id>{sprite});
    CHECK(r.hit(590, 50).empty());
}

TEST_CASE("picking: a custom HitShape path payload is hit on the iPad") {
    Rig r;
    Id element = r.box(0, 0, 100, 100);
    std::vector<Vec2> path{{0, 0}, {50, 0}, {0, 50}};
    Hash128 shape = r.w->payloads().put(path.data(), path.size() * sizeof(Vec2), r.w->step_number());
    r.hit_shape(element, HitShapeKind::Custom, shape);
    r.settle();
    CHECK(r.hit(10, 10) == std::vector<Id>{element});
    CHECK(r.hit(80, 80).empty());
}

TEST_CASE("picking: hit tests at an earlier step use the placements of that step") {
    Rig r;
    Id e = r.box(0, 0, 10, 10);
    r.settle();
    uint64_t before = r.shown();
    Placement p = *r.w->get<Placement>(e);
    p.pos = {100, 0, 0};
    r.w->set(e, p);
    r.settle();
    Id born = r.box(0, 0, 10, 10);
    r.settle();
    auto at = [&](double x, uint64_t step) {
        std::vector<Id> out;
        for (const Hit& h : r.lib.picking().at({x, 5}, step, Source::Finger, 0)) out.push_back(h.element.id);
        return out;
    };
    CHECK(at(5, before) == std::vector<Id>{e});
    CHECK(at(105, before).empty());
    CHECK(at(105, r.w->board_step()) == std::vector<Id>{e});
    CHECK(at(5, r.w->board_step()) == std::vector<Id>{born});
    HitHistory none;
    none.steps = 0;
    r.w->set(r.root, none);
    for (int i = 0; i < 3; ++i) r.settle();
    p.pos = {200, 0, 0};
    r.w->set(e, p);
    r.settle();
    CHECK(at(205, before) == std::vector<Id>{e});
}

TEST_CASE("routing: a touch is hit-tested once at touch-down and stays captured until it lifts") {
    Rig r;
    Id a = r.box(0, 0, 10, 10);
    Id b = r.box(50, 0, 10, 10);
    r.raw_input(a);
    r.raw_input(b);
    r.settle();
    r.feed(pointer(1, Phase::Down, 5, 5));
    CHECK(r.router->targets(1) == std::vector<Id>{a});
    r.feed(pointer(1, Phase::Move, 55, 5));
    r.feed(pointer(1, Phase::Up, 55, 5));
    CHECK(r.raw_phases(a) == std::vector<Phase>{Phase::Down, Phase::Move, Phase::Up});
    CHECK(r.raw_phases(b).empty());
}

TEST_CASE("routing: HandlesGestures All receives raw input; otherwise records are unhandled") {
    Rig r;
    Id parent = r.box(0, 0, 100, 100);
    Id child = r.box(0, 0, 10, 10, parent);
    r.raw_input(parent);
    r.settle();
    r.feed(pointer(1, Phase::Down, 5, 5));
    r.feed(pointer(1, Phase::Up, 5, 5));
    CHECK(r.raw_phases(parent) == std::vector<Phase>{Phase::Down, Phase::Up});
    CHECK(r.raw_phases(child).empty());

    r.w->remove<HandlesGestures>(parent);
    r.settle();
    r.raw.clear();
    std::vector<Phase> unhandled;
    r.router->hook(Hook::Unhandled, "u", [&](World&, const Input& in) {
        unhandled.push_back(in.phase);
        return Flow::Pass;
    });
    r.feed(pointer(2, Phase::Down, 5, 5, Source::Pencil));
    r.feed(pointer(2, Phase::Up, 5, 5, Source::Pencil));
    CHECK(unhandled == std::vector<Phase>{Phase::Down, Phase::Up});

    r.router->hook(Hook::Intercept, "i", [](World&, const Input& in) { return in.source == source_id(Source::Finger) ? Flow::Stop : Flow::Pass; });
    r.raw.clear();
    r.feed(pointer(3, Phase::Down, 5, 5));
    r.feed(pointer(3, Phase::Up, 5, 5));
    CHECK(r.raw.empty());
    r.router->unhook("i");
    r.raw_input(r.root);
    r.feed(pointer(4, Phase::Down, 5, 5));
    CHECK(r.raw_phases(r.root) == std::vector<Phase>{Phase::Down});
}

TEST_CASE("routing: code takes and releases capture") {
    Rig r;
    Id a = r.box(0, 0, 10, 10);
    Id other = r.box(50, 0, 10, 10);
    r.raw_input(a);
    r.settle();
    r.feed(pointer(1, Phase::Down, 5, 5));
    r.router->capture(1, other);
    CHECK(r.router->captured(1) == other);
    r.feed(pointer(1, Phase::Move, 6, 5));
    r.router->release(1);
    r.feed(pointer(1, Phase::Move, 7, 5));
    CHECK(r.raw_phases(other) == std::vector<Phase>{Phase::Move});
    CHECK(r.raw_phases(a) == std::vector<Phase>{Phase::Down, Phase::Move});
}

TEST_CASE("arena: a sole member wins at once, the first to accept wins, the last one not rejecting wins") {
    Rig r;
    std::vector<std::string> log;
    Id e = r.box(0, 0, 10, 10);
    r.w->add<it::ProbeA>(e);
    r.settle();
    r.router->recognize("a", type_of<it::ProbeA>(), probe<it::ProbeA>(log, "a"));
    r.feed(pointer(1, Phase::Down, 5, 5));
    CHECK(log == std::vector<std::string>{"a won"});
    r.feed(pointer(1, Phase::Up, 5, 5));

    log.clear();
    r.w->add<it::ProbeB>(r.root);
    r.settle();
    r.router->recognize("b", type_of<it::ProbeB>(), probe<it::ProbeB>(log, "b", [](Probe& p) {
                            p.on_event = [](Probe& self, const Input& in) {
                                if (in.phase == Phase::Move) self.accept(in.pointer);
                            };
                        }));
    r.feed(pointer(2, Phase::Down, 5, 5));
    CHECK(log.empty());
    r.feed(pointer(2, Phase::Move, 6, 5));
    CHECK(log == std::vector<std::string>{"b won", "a lost"});
    r.feed(pointer(2, Phase::Up, 6, 5));

    log.clear();
    r.router->recognize("b", type_of<it::ProbeB>(), probe<it::ProbeB>(log, "b", [](Probe& p) {
                            p.on_event = [](Probe& self, const Input& in) {
                                if (in.phase == Phase::Move) self.reject(in.pointer);
                            };
                        }));
    r.feed(pointer(3, Phase::Down, 5, 5));
    r.feed(pointer(3, Phase::Move, 6, 5));
    CHECK(log == std::vector<std::string>{"b lost", "a won"});
}

TEST_CASE("arena: at the lift the first member wins, unless the arena is held until release") {
    Rig r;
    std::vector<std::string> log;
    Id e = r.box(0, 0, 10, 10);
    r.w->add<it::ProbeA>(e);
    r.w->add<it::ProbeB>(r.root);
    r.settle();
    Probe* holder = nullptr;
    r.router->recognize("a", type_of<it::ProbeA>(), probe<it::ProbeA>(log, "a"));
    r.router->recognize("b", type_of<it::ProbeB>(), [&](Router& router, Handle h) {
        auto p = probe<it::ProbeB>(log, "b", [&](Probe& p) {
            holder = &p;
            p.on_event = [](Probe& self, const Input& in) {
                if (in.phase == Phase::Up) self.hold(in.pointer);
            };
        })(router, h);
        return p;
    });
    r.feed(pointer(1, Phase::Down, 5, 5));
    r.feed(pointer(1, Phase::Up, 5, 5));
    CHECK(log.empty());
    holder->release(1);
    CHECK(log == std::vector<std::string>{"a won", "b lost"});
}

TEST_CASE("arena: a recognizer that waits for another to fail wins only after it fails, and loses if the other wins") {
    Rig r;
    std::vector<std::string> log;
    Id e = r.box(0, 0, 10, 10);
    r.w->add<it::ProbeA>(e);
    r.w->add<it::ProbeB>(e);
    r.settle();
    Probe* doubled = nullptr;
    r.router->recognize("single", type_of<it::ProbeA>(), probe<it::ProbeA>(log, "single", [](Probe& p) {
                            p.k = GestureKind::Tap;
                            p.waits = gesture_bit(GestureKind::DoubleTap);
                            p.on_event = [](Probe& self, const Input& in) {
                                if (in.phase == Phase::Up) self.accept(in.pointer);
                            };
                        }));
    r.router->recognize("double", type_of<it::ProbeB>(), probe<it::ProbeB>(log, "double", [&](Probe& p) {
                            p.k = GestureKind::DoubleTap;
                            doubled = &p;
                        }));
    r.feed(pointer(1, Phase::Down, 5, 5));
    r.feed(pointer(1, Phase::Up, 5, 5));
    CHECK(log == std::vector<std::string>{"double won", "single lost"});

    log.clear();
    r.router->recognize("double", type_of<it::ProbeB>(), probe<it::ProbeB>(log, "double", [&](Probe& p) {
                            p.k = GestureKind::DoubleTap;
                            doubled = &p;
                            p.on_event = [](Probe& self, const Input& in) {
                                if (in.phase == Phase::Up) self.hold(in.pointer);
                            };
                        }));
    r.feed(pointer(2, Phase::Down, 5, 5));
    r.feed(pointer(2, Phase::Up, 5, 5));
    CHECK(log.empty());
    doubled->reject(2);
    CHECK(log == std::vector<std::string>{"double lost", "single won"});
}

TEST_CASE("arena: a recognizer that runs alongside sees every record and neither wins nor blocks anyone") {
    Rig r;
    std::vector<std::string> log;
    Id e = r.box(0, 0, 10, 10);
    r.w->add<it::ProbeA>(e);
    r.w->add<it::ProbeB>(r.root);
    r.settle();
    Probe* side = nullptr;
    r.router->recognize("a", type_of<it::ProbeA>(), probe<it::ProbeA>(log, "a"));
    r.router->recognize("side", type_of<it::ProbeB>(), probe<it::ProbeB>(log, "side", [&](Probe& p) {
                            p.beside = true;
                            side = &p;
                        }));
    r.feed(pointer(1, Phase::Down, 5, 5));
    CHECK(log == std::vector<std::string>{"a won"});
    r.feed(pointer(1, Phase::Move, 50, 5));
    REQUIRE(side);
    CHECK(side->seen.size() == 2);
    r.feed(pointer(1, Phase::Up, 50, 5));
    CHECK(log == std::vector<std::string>{"a won"});
}

TEST_CASE("arena: a winner cancels raw records to the element receiving them, once") {
    Rig r;
    std::vector<std::string> log;
    Id e = r.box(0, 0, 10, 10);
    r.raw_input(e);
    r.w->add<it::ProbeA>(e);
    r.w->add<it::ProbeB>(e);
    r.settle();
    r.router->recognize("a", type_of<it::ProbeA>(), probe<it::ProbeA>(log, "a", [](Probe& p) {
                            p.on_event = [](Probe& self, const Input& in) {
                                if (in.phase == Phase::Move) self.accept(in.pointer);
                            };
                        }));
    r.router->recognize("b", type_of<it::ProbeB>(), probe<it::ProbeB>(log, "b"));
    r.settle();
    r.feed(pointer(1, Phase::Down, 5, 5));
    r.feed(pointer(1, Phase::Move, 6, 5));
    r.feed(pointer(1, Phase::Move, 7, 5));
    r.feed(pointer(1, Phase::Up, 7, 5));
    CHECK(r.raw_phases(e) == std::vector<Phase>{Phase::Down, Phase::Cancel});
}

TEST_CASE("arena: gestures an element handles itself keep its ancestors' recognizers of that kind out") {
    Rig r;
    std::vector<std::string> log;
    Id game = r.box(0, 0, 10, 10);
    r.handles(game, gesture_bit(GestureKind::Navigate));
    r.w->add<it::ProbeA>(r.root);
    r.w->add<it::ProbeB>(r.root);
    r.settle();
    r.router->recognize("nav", type_of<it::ProbeA>(), probe<it::ProbeA>(log, "nav", [](Probe& p) { p.k = GestureKind::Navigate; }));
    r.router->recognize("tap", type_of<it::ProbeB>(), probe<it::ProbeB>(log, "tap", [](Probe& p) { p.k = GestureKind::Tap; }));
    r.feed(pointer(1, Phase::Down, 5, 5));
    CHECK(log == std::vector<std::string>{"tap won"});
    r.feed(pointer(1, Phase::Up, 5, 5));
    log.clear();
    r.feed(pointer(2, Phase::Down, 50, 50));
    r.feed(pointer(2, Phase::Up, 50, 50));
    CHECK(log == std::vector<std::string>{"nav won", "tap lost"});
}

TEST_CASE("routing: the escape gesture sees every touch, even ones a hook takes, and cancels everything") {
    Rig r;
    std::vector<std::string> log;
    Id game = r.box(0, 0, 100, 100);
    r.raw_input(game);
    r.w->add<it::ProbeA>(game);
    r.settle();
    r.router->recognize("a", type_of<it::ProbeA>(), probe<it::ProbeA>(log, "a", [](Probe& p) { p.cancel_raw = false; }));
    struct Escape : Recognizer {
        std::set<PointerId> down;
        GestureKind kind() const override { return GestureKind::Escape; }
        bool admit(const Input& in) override { return down.insert(in.pointer).second; }
        void event(const Input& in) override {
            if (in.phase == Phase::Up) down.erase(in.pointer);
            if (down.size() == 4) router->escape();
        }
    };
    r.router->reserve_escape([](Router&, Handle) { return std::make_unique<Escape>(); });
    r.router->hook(Hook::Intercept, "takes 4", [](World&, const Input& in) { return in.pointer == 4 ? Flow::Stop : Flow::Pass; });
    for (PointerId p = 1; p <= 3; ++p) r.feed(pointer(p, Phase::Down, 5, 5));
    CHECK(r.raw_phases(game).size() == 3);
    r.feed(pointer(4, Phase::Down, 5, 5));
    CHECK(r.raw_phases(game).size() == 6);
    CHECK(std::count(log.begin(), log.end(), "a lost") == 3);
    REQUIRE(r.gestures.size() == 1);
    CHECK(r.gestures[0].first == r.viewer);
    CHECK(r.gestures[0].second.kind == GestureKind::Escape);
    r.feed(pointer(1, Phase::Move, 6, 5));
    CHECK(r.raw_phases(game).size() == 6);
}

TEST_CASE("actions: contexts by priority, a sink consumes, focused contexts apply only with focus inside them") {
    Rig r;
    auto bindings = [&](std::vector<Binding> list) { return r.w->payloads().put(list.data(), list.size() * sizeof(Binding), r.w->step_number()); };
    Binding undo;
    undo.action = 1;
    undo.code = 29;
    Id board = r.root;
    ActionContext shortcuts;
    shortcuts.priority = 0;
    shortcuts.bindings = bindings({undo});
    r.w->set(board, shortcuts);
    Id game = r.box(0, 0, 10, 10);
    r.bind(Source::Keyboard, InputBindingTarget::Focus);
    Binding jump = undo;
    jump.action = 2;
    ActionContext play;
    play.priority = 10;
    play.scope = Scope::Focused;
    play.bindings = bindings({jump});
    r.w->set(game, play);
    r.settle();
    r.feed(key(29, Phase::Down));
    REQUIRE(r.actions.size() == 1);
    CHECK(r.actions[0].first == board);
    CHECK(r.actions[0].second.action == 1);
    CHECK(r.actions[0].second.phase == ActionPhase::Pressed);

    r.actions.clear();
    r.router->focus(game);
    r.w->dispatch();
    CHECK(r.w->get<Focus>(r.viewer)->element == game);
    REQUIRE(r.actions.size() == 1);
    CHECK(r.actions[0].first == board);
    CHECK(r.actions[0].second.phase == ActionPhase::Released);
    r.actions.clear();
    r.feed(key(29, Phase::Up));
    CHECK(r.actions.empty());
    r.feed(key(29, Phase::Down));
    r.feed(key(29, Phase::Up));
    REQUIRE(r.actions.size() == 2);
    CHECK(r.actions[0].second.action == 2);
    CHECK(r.actions[1].second.phase == ActionPhase::Released);

    r.actions.clear();
    play.sink = 0;
    r.w->set(game, play);
    r.settle();
    r.feed(key(29, Phase::Down));
    CHECK(r.actions.size() == 2);
    r.feed(key(29, Phase::Up));

    r.actions.clear();
    r.raw.clear();
    play.enabled = 0;
    r.w->set(game, play);
    shortcuts.enabled = 0;
    r.w->set(board, shortcuts);
    r.settle();
    r.feed(key(30, Phase::Down));
    CHECK(r.actions.empty());
    REQUIRE(r.raw.size() == 1);
    CHECK(r.raw[0].first == game);
}

TEST_CASE("bindings: direct pointer targets do not wait for streamed content") {
    Rig r;
    Id target = r.box(0, 0, 10, 10);
    r.raw_input(target);
    r.bind(Source::Finger, InputBindingTarget::Focus);
    r.router->focus(target);
    int checks = 0;
    r.router->loaded = [&](const Box2&) {
        ++checks;
        return false;
    };
    r.feed(pointer(1, Phase::Down, 5, 5));
    r.feed(pointer(1, Phase::Up, 5, 5));
    CHECK(checks == 0);
    CHECK(r.raw_phases(target) == std::vector<Phase>{Phase::Down, Phase::Up});
}

TEST_CASE("bindings: keyboard Focus, controller element, unbound source and invalid UnderPointer") {
    Rig r;
    Id field = r.box(0, 0, 10, 10);
    Id controller = r.box(20, 0, 10, 10);
    r.bind(Source::Keyboard, InputBindingTarget::Focus);
    r.bind(Source::Gamepad, InputBindingTarget::Element, controller);
    r.router->focus(field);
    r.feed(key(30, Phase::Down));
    r.feed(key(30, Phase::Up));
    r.feed(key(1, Phase::Down, Source::Gamepad));
    r.feed(key(1, Phase::Up, Source::Gamepad));
    REQUIRE(r.raw.size() == 4);
    CHECK(r.raw[0].first == field);
    CHECK(r.raw[1].first == field);
    CHECK(r.raw[2].first == controller);
    CHECK(r.raw[3].first == controller);

    r.raw.clear();
    r.feed(key(2, Phase::Down, Source::Trackpad));
    CHECK(r.raw.empty());
    r.bind(Source::Keyboard, InputBindingTarget::UnderPointer);
    r.feed(key(3, Phase::Down));
    CHECK(r.raw.empty());
    r.bind(Source::Trackpad, InputBindingTarget::UnderPointer);
    r.feed(pointer(4, Phase::Down, 5, 5, Source::Trackpad));
    CHECK(r.raw.empty());
}

TEST_CASE("actions: a HUD element's touch is remapped into an app as a key, never through agent code") {
    Rig r;
    Id app = r.box(0, 0, 1000, 1000);
    Id button = r.box(10, 10, 20, 20, {}, 5);
    Binding b;
    b.kind = Kind::Pointer;
    b.source = Source::Finger;
    b.remap_to = app;
    b.remap_kind = Kind::Key;
    b.remap_source = source_id(Source::Gamepad);
    b.remap_code = 7;
    ActionContext hud;
    hud.bindings = r.w->payloads().put(&b, sizeof(b), r.w->step_number());
    r.w->set(button, hud);
    r.settle();
    r.feed(pointer(1, Phase::Down, 15, 15));
    r.feed(pointer(1, Phase::Move, 16, 15));
    r.feed(pointer(1, Phase::Up, 16, 15));
    REQUIRE(r.raw.size() == 2);
    for (auto& [id, in] : r.raw) {
        CHECK(id == app);
        CHECK(in.kind == Kind::Key);
        CHECK(in.source == source_id(Source::Gamepad));
        CHECK(in.code == 7);
    }
    CHECK(r.raw[0].second.phase == Phase::Down);
    CHECK(r.raw[1].second.phase == Phase::Up);
}

TEST_CASE("focus: keys and text go to the focused element and up the tree; Pencil double-tap to the held element, else focus") {
    Rig r;
    Id panel = r.box(0, 0, 100, 100);
    Id field = r.box(0, 0, 10, 10, panel);
    Id canvas = r.box(200, 0, 100, 100);
    r.bind(Source::Keyboard, InputBindingTarget::Focus);
    r.raw_input(canvas);
    r.settle();
    r.router->focus(field);
    r.feed(key(4, Phase::Down));
    Input t;
    t.kind = Kind::Text;
    t.source = source_id(Source::Keyboard);
    t.text_len = 1;
    t.text[0] = 'a';
    r.feed(t);
    REQUIRE(r.raw.size() == 2);
    CHECK(r.raw[0].first == field);
    CHECK(r.raw[1].first == field);
    CHECK(r.raw[1].second.kind == Kind::Text);

    r.raw.clear();
    Input tap;
    tap.kind = Kind::PencilTap;
    tap.source = source_id(Source::Pencil);
    r.feed(pointer(1, Phase::Down, 250, 50, Source::Pencil));
    r.feed(tap);
    REQUIRE(r.raw.size() == 2);
    CHECK(r.raw[1].first == canvas);
    CHECK(r.raw[1].second.kind == Kind::PencilTap);
    r.feed(pointer(1, Phase::Up, 250, 50, Source::Pencil));
    r.raw.clear();
    r.settle();
    r.feed(tap);
    REQUIRE(r.raw.size() == 1);
    CHECK(r.raw[0].first == field);

    r.raw.clear();
    Input squeeze;
    squeeze.kind = Kind::PencilSqueeze;
    squeeze.source = source_id(Source::Pencil);
    squeeze.flags = kPositioned;
    squeeze.at = {250, 50};
    r.feed(squeeze);
    REQUIRE(r.raw.size() == 1);
    CHECK(r.raw[0].first == canvas);
}

TEST_CASE("routing: a touch on content not loaded waits for it, then routes in order; too long and the node resolves it") {
    Rig r;
    Id e = r.box(0, 0, 10, 10);
    r.raw_input(e);
    r.settle();
    bool ready = false;
    r.router->loaded = [&](const Box2&) { return ready; };
    r.feed(pointer(1, Phase::Down, 5, 5));
    r.feed(pointer(1, Phase::Move, 6, 5));
    r.router->tick(0);
    r.w->dispatch();
    CHECK(r.raw.empty());
    ready = true;
    r.router->tick(0);
    r.w->dispatch();
    CHECK(r.raw_phases(e) == std::vector<Phase>{Phase::Down, Phase::Move});
    r.feed(pointer(1, Phase::Up, 6, 5));

    ready = false;
    r.raw.clear();
    r.feed(pointer(2, Phase::Down, 5, 5));
    for (uint64_t i = 0; i <= r.lib.picking().history_steps(); ++i) r.settle();
    r.router->tick(0);
    r.feed(pointer(2, Phase::Up, 5, 5));
    auto out = all_of(r.router->outgoing());
    REQUIRE(out.size() == 2);
    for (const Input& in : out) {
        CHECK((in.flags & kResolve));
        CHECK(!in.target);
    }
    CHECK(r.raw.empty());
}

TEST_CASE("routing: an unknown custom shape is handed to node-side resolution") {
    Rig r;
    Id element = r.box(0, 0, 100, 100);
    r.hit_shape(element, HitShapeKind::Custom);
    r.settle();
    r.feed(pointer(1, Phase::Down, 50, 50));
    r.feed(pointer(1, Phase::Up, 50, 50));
    auto out = all_of(r.router->outgoing());
    REQUIRE(out.size() == 2);
    CHECK(out[0].target == element);
    CHECK(out[1].target == Id{});
    CHECK((out[0].flags & kResolve));
    CHECK((out[1].flags & kResolve));
    NodeResolver node(r.lib.picking());
    for (Input& request : out) {
        REQUIRE(node.resolve(*r.w, request));
        CHECK(request.target == r.root);
        CHECK((request.flags & kResolve) == 0);
    }
    CHECK(r.raw.empty());
}

TEST_CASE("routing: records for an element another device owns go out on the stream; events go through send_event") {
    Rig r;
    Id theirs = r.w->create(r.root);
    Authority a;
    a.device = kOther;
    Placement p;
    r.w->set(theirs, p);
    r.w->set(theirs, Bounds{{0, 0, 0}, {10, 10, 0}});
    r.raw_input(theirs);
    r.w->set(theirs, a);
    r.settle();
    std::vector<Id> sent;
    r.router->send_event = [&](Id e, TypeId, const void*, size_t) { sent.push_back(e); };
    r.feed(pointer(1, Phase::Down, 5, 5));
    r.feed(pointer(1, Phase::Up, 5, 5));
    CHECK(r.raw.empty());
    auto out = all_of(r.router->outgoing());
    REQUIRE(out.size() == 2);
    CHECK(out[0].target == theirs);
    Gesture g;
    r.router->raise(theirs, g);
    r.router->raise(r.viewer, g);
    CHECK(sent == std::vector<Id>{theirs});

    r.router->may_change = [&](World&, Id e) { return e != theirs; };
    r.feed(pointer(2, Phase::Down, 5, 5));
    CHECK(all_of(r.router->outgoing()).size() == 2);
}

TEST_CASE("routing: predicted samples reach recognizers only, and a late settled value reaches the element") {
    Rig r;
    std::vector<std::string> log;
    Id e = r.box(0, 0, 10, 10);
    r.raw_input(e);
    r.w->add<it::ProbeA>(e);
    r.settle();
    Probe* seen = nullptr;
    r.router->recognize("a", type_of<it::ProbeA>(), probe<it::ProbeA>(log, "a", [&](Probe& p) {
                            p.cancel_raw = false;
                            seen = &p;
                        }));
    r.feed(pointer(1, Phase::Down, 5, 5, Source::Pencil));
    Input predicted = pointer(1, Phase::Move, 6, 5, Source::Pencil);
    predicted.flags = kPredicted;
    r.feed(predicted);
    REQUIRE(seen);
    CHECK(seen->seen.size() == 2);
    CHECK(r.raw_phases(e) == std::vector<Phase>{Phase::Down});
    r.feed(pointer(1, Phase::Up, 6, 5, Source::Pencil));
    Input settle;
    settle.kind = Kind::Settle;
    settle.source = source_id(Source::Pencil);
    settle.pointer = 1;
    settle.of = 1;
    settle.pressure = 0.4f;
    r.feed(settle);
    REQUIRE(r.raw.back().second.kind == Kind::Settle);
    CHECK(r.raw.back().first == e);
}

TEST_CASE("routing: the node resolves an under-pointer hit at the record's step and captures it") {
    Rig r;
    Id game = r.box(0, 0, 100, 100);
    r.raw_input(game);
    Id view = r.box(200, 0, 100, 100);
    r.raw_input(view);
    Id part = r.box(10, 10, 20, 20, view);
    r.raw_input(part);
    r.settle();
    uint64_t before = r.shown();
    Placement p = *r.w->get<Placement>(game);
    p.pos = {500, 0, 0};
    r.w->set(game, p);
    r.settle();

    NodeResolver node(r.lib.picking());
    Input down = pointer(1, Phase::Down, 50, 50);
    down.flags = kResolve;
    down.step = before;
    REQUIRE(node.resolve(*r.w, down));
    CHECK(down.target == game);
    CHECK_FALSE((down.flags & kResolve));
    Input move = pointer(1, Phase::Move, 250, 50);
    move.flags = kResolve;
    move.step = r.shown();
    REQUIRE(node.resolve(*r.w, move));
    CHECK(move.target == game);
    Input up = move;
    up.phase = Phase::Up;
    REQUIRE(node.resolve(*r.w, up));
    Input empty = pointer(2, Phase::Down, 1000, 1000);
    empty.flags = kResolve;
    CHECK(node.resolve(*r.w, empty));
    CHECK(empty.target == r.root);
    Input stale = pointer(5, Phase::Down, 1000, 1000);
    stale.flags = kResolve;
    stale.target = view;
    stale.step = r.shown();
    REQUIRE(node.resolve(*r.w, stale));
    CHECK(stale.target == r.root);

    Input inner = pointer(3, Phase::Down, 215, 15);
    inner.flags = kResolve;
    inner.target = view;
    inner.step = r.shown();
    REQUIRE(node.resolve(*r.w, inner));
    CHECK(inner.target == part);
    Input outside = pointer(4, Phase::Down, 280, 80);
    outside.flags = kResolve;
    outside.target = view;
    outside.step = r.shown();
    REQUIRE(node.resolve(*r.w, outside));
    CHECK(outside.target == view);
}

TEST_CASE("routing: a view and its screen map screen points to the board") {
    ViewState view;
    view.camera = {100, 50, 0};
    view.zoom = 2;
    Screen screen;
    screen.size = {800, 600};
    Vec2d centre = board_point(view, screen, {400, 300});
    CHECK(centre.x == 100);
    CHECK(centre.y == 50);
    Vec2d corner = board_point(view, screen, {0, 0});
    CHECK(corner.x == 100 - 200);
    CHECK(corner.y == 50 - 150);
}
