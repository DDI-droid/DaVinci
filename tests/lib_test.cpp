#include <doctest/doctest.h>

#include <unistd.h>

#include <cmath>
#include <filesystem>

#include "assets.hpp"
#include "scratch_dir.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/freehand.hpp"
#include "davinci/payloads.hpp"
#include "davinci/save.hpp"
#include "davinci/sync_client.hpp"
#include "davinci/sync_server.hpp"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"
#include "test_world.hpp"

using namespace dv;

namespace libtest {
// A shape whose bounds code waits, as one waits for its payload.
struct Waiting {
    float size = 1;
};
} // namespace libtest

DV_FIELDS(libtest::Waiting, size)
DV_SPARSE(libtest::Waiting)

namespace {

std::vector<Vec3> wavy(int n) {
    std::vector<Vec3> pts;
    for (int i = 0; i < n; ++i) pts.push_back({float(i) * 3.0f, std::sin(float(i) * 0.2f) * 20.0f, 0.4f + 0.3f * std::sin(float(i) * 0.05f)});
    return pts;
}

struct Board {
    std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    board::Library lib{*w};
    Id root = lib.open();
};

// Synthetic pen samples at the Pencil's 240 Hz.
std::vector<ink::Sample> pen(int n) {
    std::vector<ink::Sample> out;
    for (const Vec3& p : wavy(n)) out.push_back({p.x, p.y, p.z, float(out.size()) * 1000.f / 240.f});
    return out;
}

std::span<const ink::Sample> part(const std::vector<ink::Sample>& s, size_t at, size_t n) {
    return std::span<const ink::Sample>(s).subspan(at, std::min(n, s.size() - at));
}

size_t children_of(World& w, Id s) {
    size_t n = 0;
    w.children(s, [&](Id) { ++n; });
    return n;
}

bool same(const std::vector<Vec2>& a, const std::vector<Vec2>& b) {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(Vec2)) == 0;
}

// Points as an outline keeps them: positions to 1/64 point at zoom 1.
std::vector<Vec2> kept(std::span<const Vec2> pts) {
    packed::State s;
    s.fields = ink::kPointFields;
    s.step = ink::position_step(1);
    std::vector<Vec2> out;
    for (const Vec2& p : pts) {
        bool ok;
        out.push_back(packed::kept(ink::point_schema(), s, p, ok));
    }
    return out;
}

freehand::Options shaping(const ink::Brush& b, bool last) {
    freehand::Options o;
    o.size = b.size;
    o.thinning = b.thinning;
    o.smoothing = b.smoothing;
    o.streamline = b.streamline;
    o.last = last;
    return o;
}

std::vector<Vec3> points_of(std::span<const ink::Sample> s) {
    std::vector<Vec3> out;
    packed::State st;
    st.fields = ink::kPenFields;
    st.step = ink::position_step(1);
    for (const ink::Sample& p : s) {
        bool ok;
        ink::Sample k = packed::kept(ink::sample_schema(), st, p, ok);
        out.push_back({k.x, k.y, k.pressure});
    }
    return out;
}

const std::vector<std::byte>* bytes_of(World& w, Hash128 h) { return w.payloads().get(h); }

bool starts_with(const std::vector<std::byte>& a, const std::vector<std::byte>& prefix) {
    return a.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), a.begin());
}

} // namespace

TEST_CASE("board: the background is white until code sets the board element's Background") {
    auto w = test_world(0);
    board::Library lib(*w);
    Id root = lib.open();
    Vec4 white = board::background(*w);
    CHECK((white.x == 1 && white.y == 1 && white.z == 1 && white.w == 1));
    w->set(root, board::Background{{0.1f, 0.2f, 0.3f, 1}});
    Vec4 set = board::background(*w);
    CHECK((set.x == 0.1f && set.y == 0.2f && set.z == 0.3f && set.w == 1));
}

TEST_CASE("freehand: shaping a stroke frame by frame gives exactly the whole-stroke outline") {
    std::vector<Vec3> pts = wavy(200);
    freehand::Options o;
    o.size = 6;
    freehand::Live live(o);
    std::vector<Vec2> last;
    size_t settled = 0;
    std::vector<Vec2> first_settled;
    for (size_t n = 1; n <= pts.size(); n += 3) {
        last = live.frame(std::span<const Vec3>(pts.data(), n));
        CHECK(live.settled_left().size() >= settled);
        if (first_settled.empty() && live.settled_left().size() >= 8) first_settled.assign(live.settled_left().begin(), live.settled_left().begin() + 8);
        settled = live.settled_left().size();
    }
    last = live.frame(pts);
    REQUIRE(first_settled.size() == 8);
    CHECK(std::memcmp(first_settled.data(), live.settled_left().data(), 8 * sizeof(Vec2)) == 0);
    std::vector<Vec2> whole = freehand::outline(pts, o);
    REQUIRE(last.size() == whole.size());
    for (size_t i = 0; i < whole.size(); ++i) {
        CHECK(last[i].x == whole[i].x);
        CHECK(last[i].y == whole[i].y);
    }
}

TEST_CASE("ink: a finished stroke stores its outline and its samples once") {
    Board b;
    std::vector<ink::Sample> s60 = pen(60);
    Id s = ink::create(*b.w, s60, ink::Brush{}, ink::Pen{}, Placement{}, b.root);
    const ink::Stroke* st = b.w->get<ink::Stroke>(s);
    REQUIRE(st);
    CHECK(st->complete == 1);
    CHECK(ink::outline(*b.w, s).size() == st->noutline);
    CHECK(same(ink::outline(*b.w, s), kept(freehand::outline(points_of(s60), shaping(ink::Brush{}, true)))));
    CHECK(b.w->get<ink::Stroke>(s)->nsamples == 60);
    CHECK(ink::samples(*b.w, s).size() == 60);
    b.w->step();
    REQUIRE(b.w->get<Bounds>(s));
    CHECK(b.w->get<Bounds>(s)->max.x > 100);
}

TEST_CASE("ink: a partial erase reshapes a stroke from its samples into the pieces outside the cut; erased whole it goes, missed it stays") {
    Board b;
    std::vector<ink::Sample> straight;
    for (int i = 0; i <= 100; ++i) straight.push_back({float(i), 0, 0.5f, float(i) * 4});
    Id s = ink::create(*b.w, straight, ink::Brush{}, ink::Pen{}, Placement{}, b.root);
    REQUIRE(s);
    auto strokes = [&] {
        std::vector<Id> out;
        b.w->query<const ink::Stroke>().each([&](Id id, const ink::Stroke&) { out.push_back(id); });
        return out;
    };
    // Each piece is whole and ends at the cut's edge, at `left` and `right` along the line.
    auto check_pieces = [&](float left, float right) {
        std::vector<Id> pieces = strokes();
        REQUIRE(pieces.size() == 2);
        CHECK(b.w->alive(s));
        for (Id id : pieces) {
            const ink::Stroke* st = b.w->get<ink::Stroke>(id);
            std::vector<ink::Sample> got = ink::samples(*b.w, id);
            CHECK(st->complete == 1);
            CHECK(got.size() == st->nsamples);
            CHECK(ink::outline(*b.w, id).size() == st->noutline);
            bool before = got.front().x < left;
            for (const ink::Sample& p : got) CHECK((before ? p.x <= left + 0.01f : p.x >= right - 0.01f));
            CHECK(std::abs((before ? got.back().x : got.front().x) - (before ? left : right)) < 0.05f);
        }
    };
    SUBCASE("across samples") {
        REQUIRE(ink::cut(*b.w, s, {50, -20}, {50, 20}, 5));
        check_pieces(45, 55);
    }
    SUBCASE("between two samples") {
        REQUIRE(ink::cut(*b.w, s, {50.5f, -20}, {50.5f, 20}, 0.2f));
        check_pieces(50.3f, 50.7f);
    }
    SUBCASE("over all of it") {
        REQUIRE(ink::cut(*b.w, s, {-10, 0}, {110, 0}, 30));
        CHECK(!b.w->alive(s));
    }
    SUBCASE("missing it") {
        Hash128 outline = b.w->get<ink::Stroke>(s)->outline;
        REQUIRE(ink::cut(*b.w, s, {50, 50}, {60, 50}, 5));
        CHECK(strokes().size() == 1);
        CHECK(b.w->get<ink::Stroke>(s)->outline == outline);
    }
    SUBCASE("still being drawn") {
        Id drawing = ink::begin(*b.w, ink::Brush{}, ink::Pen{}, Placement{}, b.root);
        CHECK(!ink::cut(*b.w, drawing, {0, -20}, {0, 20}, 5));
    }
}

TEST_CASE("bounds: a shape waiting for its payload is tried again only once a payload arrives, never every step") {
    Board b;
    b.w->component<libtest::Waiting>(Storage::Sparse);
    int tries = 0;
    bool ready = false;
    b.lib.derive_bounds([](World& w) { return w.type<libtest::Waiting>(); }, [&](World&, Id, Bounds& out) {
        ++tries;
        if (ready) out = Bounds{{0, 0, 0}, {1, 1, 0}};
        return ready;
    });
    Id e = b.w->create(b.root);
    b.w->set(e, Placement{});
    b.w->set(e, libtest::Waiting{});
    b.w->step();
    CHECK(tries == 1);
    for (int k = 0; k < 5; ++k) b.w->step();
    CHECK(tries == 1);
    CHECK(!b.w->has<Bounds>(e));
    ready = true;
    const char arrived[] = "a payload";
    b.w->payloads().put(arrived, sizeof(arrived), b.w->step_number());
    b.w->step();
    CHECK(tries == 2);
    CHECK(b.w->has<Bounds>(e));
}

TEST_CASE("bounds: derived bounds go when the element stops carrying a shape; bounds code set on a shapeless element stay") {
    Board b;
    Id s = ink::create(*b.w, pen(60), ink::Brush{}, ink::Pen{}, Placement{}, b.root);
    Id boxed = b.w->create(b.root);
    b.w->set(boxed, Bounds{{0, 0, 0}, {10, 10, 0}});
    b.w->step();
    REQUIRE(b.w->has<Bounds>(s));
    b.w->remove<ink::Stroke>(s);
    b.w->step();
    b.w->step();
    CHECK(!b.w->has<Bounds>(s));
    REQUIRE(b.w->has<Bounds>(boxed));
    CHECK(b.w->get<Bounds>(boxed)->max.x == 10);
}

TEST_CASE("ink: drawn live, settled points extend the outline payload in sealed blocks; no child elements; ending gives the stroke made at once") {
    Board b;
    std::vector<ink::Sample> pts = pen(160);
    ink::Brush brush;
    Id s = ink::begin(*b.w, brush, ink::Pen{}, Placement{}, b.root);
    std::vector<Vec3> kept_pts = points_of(pts);
    freehand::Live reference(shaping(brush, false));
    std::vector<Vec2> expect;
    std::vector<std::byte> last;
    size_t versions = 0;
    for (size_t i = 0; i < pts.size(); i += 7) {
        ink::add(*b.w, s, part(pts, i, 7));
        b.w->step();
        expect = reference.frame(std::span<const Vec3>(kept_pts.data(), std::min(i + 7, pts.size())));
        const ink::Stroke* st = b.w->get<ink::Stroke>(s);
        if (!st->outline) continue;
        const std::vector<std::byte>* now = bytes_of(*b.w, st->outline);
        REQUIRE(now);
        CHECK(starts_with(*now, last));
        versions += *now != last;
        last = *now;
    }
    CHECK(versions >= 3);
    CHECK(children_of(*b.w, s) == 0);
    CHECK(b.w->get<ink::Stroke>(s)->noutline % packed::kBlock == 0);
    CHECK(b.w->get<ink::Unsettled>(s)->size > 0);
    CHECK(same(ink::outline(*b.w, s), kept(expect)));
    CHECK(b.w->get<ink::Input>(s)->shaped == pts.size());
    ink::end(*b.w, s);
    b.w->step();
    b.w->step();
    CHECK(!b.w->has<ink::Unsettled>(s));
    CHECK(!b.w->has<ink::Input>(s));
    REQUIRE(b.w->get<ink::Stroke>(s)->complete == 1);
    CHECK(starts_with(*bytes_of(*b.w, b.w->get<ink::Stroke>(s)->outline), last));
    Id once = ink::create(*b.w, pts, brush);
    CHECK(same(ink::outline(*b.w, s), ink::outline(*b.w, once)));
    CHECK(b.w->get<ink::Stroke>(s)->nsamples == pts.size());
    CHECK(b.w->get<ink::Stroke>(s)->samples == b.w->get<ink::Stroke>(once)->samples);
}

TEST_CASE("ink: more samples than wait between steps go into the samples payload, are shaped, and are kept once finished") {
    Board b;
    std::vector<ink::Sample> pts = pen(int(ink::kPending) * 3 + 17);
    Id s = ink::begin(*b.w, ink::Brush{});
    ink::add(*b.w, s, pts);
    CHECK(b.w->get<ink::Stroke>(s)->nsamples == ink::kPending * 3);
    CHECK(b.w->get<ink::Input>(s)->count == 17);
    ink::end(*b.w, s);
    b.w->step();
        CHECK(b.w->get<ink::Stroke>(s)->nsamples == pts.size());
    Id once = ink::create(*b.w, pts, ink::Brush{});
    CHECK(same(ink::outline(*b.w, s), ink::outline(*b.w, once)));
}

TEST_CASE("ink: the shaping system can be replaced on one board; unshaped samples are kept and reported, never looped on") {
    Board b;
    int ran = 0;
    std::vector<std::string> errors;
    b.w->on_error = [&](const std::string& m) { errors.push_back(m); };
    b.w->replace_system("dv.ink.shape", [&](World&) { ++ran; });
    Id s = ink::begin(*b.w, ink::Brush{});
    ink::add(*b.w, s, pen(40));
    b.w->step();
    CHECK(ran == 1);
    CHECK(!b.w->get<ink::Stroke>(s)->outline);
    CHECK(b.w->get<ink::Unsettled>(s)->size == 0);
    CHECK(errors.empty());
    for (int i = 0; i < 3; ++i) b.w->step();
    ink::add(*b.w, s, pen(int(ink::kPending) * 4));
    CHECK(b.w->get<ink::Stroke>(s)->nsamples == ink::kPending * 4);
    REQUIRE(errors.size() == 1);
    CHECK(errors[0].find("not being shaped") != std::string::npos);
    b.w->enable_system("dv.ink.shape", false);
    ink::add(*b.w, s, pen(10));
    CHECK(errors.size() == 1);
}

namespace {

// Passes a link's traffic through and counts payload bytes; while `hold` is set, payload chunks wait, as on a backed-up link.
class Counting : public sync::Link {
public:
    explicit Counting(std::unique_ptr<sync::Link> l) : l_(std::move(l)) {}
    bool send(const std::byte* p, size_t n) override {
        bytes += n;
        pending_.insert(pending_.end(), p, p + n);
        std::vector<std::byte> now;
        sync::each_raw_frame(pending_, [&](const std::byte* f, size_t m) {
            bool chunk = sync::Msg(uint8_t(f[4])) == sync::Msg::BlobChunk;
            if (chunk) {
                Reader r(f + 5, m - 5);
                for (int i = 0; i < 6; ++i) r.u64();
                blob_bytes += r.bytes().second;
            }
            if (chunk && hold) held_.emplace_back(f, f + m);
            else now.insert(now.end(), f, f + m);
        });
        return now.empty() || l_->send(now.data(), now.size());
    }
    void release() {
        hold = false;
        for (auto& f : held_) l_->send(f.data(), f.size());
        held_.clear();
    }
    bool hold = false;
    void recv(std::vector<std::byte>& into) override { l_->recv(into); }
    bool up() const override { return l_->up(); }
    void close() override { l_->close(); }
    int fd() const override { return l_->fd(); }
    void on_arrival(std::function<void()> f) override { l_->on_arrival(std::move(f)); }
    size_t unsent() const override { return l_->unsent(); }
    size_t bytes = 0, blob_bytes = 0;

private:
    std::unique_ptr<sync::Link> l_;
    std::vector<std::byte> pending_;
    std::vector<std::vector<std::byte>> held_;
};

// A node and two iPads on loop links; the node's links to them are counted.
struct Trio {
    sync::Timing timing{60, 2, 2};
    Board node;
    std::unique_ptr<sync::Server> server;
    struct Pad {
        std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
        std::unique_ptr<sync::Client> c;
        Counting* down = nullptr;
        std::unique_ptr<board::Library> lib;
    } a, b;
    explicit Trio(uint64_t key) {
        timing.pull_wait = 4;
        server = std::make_unique<sync::Server>(*node.w, key, timing);
        a.c = std::make_unique<sync::Client>(*a.w, key * 10 + 1, timing);
        b.c = std::make_unique<sync::Client>(*b.w, key * 10 + 2, timing);
        for (Pad* pad : {&a, &b}) {
            auto [x, y] = sync::loop_pair();
            auto counted = std::make_unique<Counting>(std::move(x));
            pad->down = counted.get();
            server->attach(std::move(counted));
            pad->c->connect(std::move(y));
        }
        run(6);
        for (Pad* pad : {&a, &b}) {
            pad->lib = std::make_unique<board::Library>(*pad->w);
            pad->lib->open();
        }
    }
    void run(int n) {
        for (int i = 0; i < n; ++i) {
            node.w->step();
            a.w->step();
            b.w->step();
        }
    }
};

} // namespace

TEST_CASE("ink: another iPad gets settled blocks as payload extensions and the end live; the finished stroke reaches it whole and identical") {
    Trio t(3);
    std::vector<ink::Sample> pts = pen(240);
    Id s = ink::begin(*t.a.w, ink::Brush{}, ink::Pen{}, Placement{}, t.node.root);
    std::vector<Hash128> seen;
    for (size_t i = 0; i < 180; i += 6) {
        ink::add(*t.a.w, s, part(pts, i, 6));
        t.run(1);
        if (const ink::Stroke* st = t.b.w->get<ink::Stroke>(s); st && st->outline && (seen.empty() || seen.back() != st->outline)) seen.push_back(st->outline);
    }
    t.run(8);
    REQUIRE(t.b.w->alive(s));
    CHECK(seen.size() >= 3);
    CHECK(children_of(*t.b.w, s) == 0);
    CHECK(!t.b.w->has<ink::Input>(s));
    REQUIRE(t.b.w->has<ink::Unsettled>(s));
    std::vector<Vec2> here = ink::outline(*t.a.w, s), there = ink::outline(*t.b.w, s);
    REQUIRE(!there.empty());
    CHECK(same(here, there));
    Hash128 drawn = t.b.w->get<ink::Stroke>(s)->outline;
    REQUIRE(bytes_of(*t.b.w, drawn));
    CHECK(t.b.down->blob_bytes == bytes_of(*t.b.w, drawn)->size());

    ink::add(*t.a.w, s, part(pts, 180, 60));
    t.run(4);
    std::vector<Vec2> before = ink::outline(*t.b.w, s);
    CHECK(same(before, ink::outline(*t.a.w, s)));
    ink::end(*t.a.w, s);
    std::vector<Vec2> done;
    for (int i = 0; i < 8; ++i) {
        t.run(1);
        std::vector<Vec2> now = ink::outline(*t.b.w, s);
        CHECK((same(now, before) || same(now, ink::outline(*t.a.w, s))));
        done = now;
    }
    const ink::Stroke* final_b = t.b.w->get<ink::Stroke>(s);
    REQUIRE(final_b);
    REQUIRE(final_b->complete == 1);
    CHECK(final_b->outline == t.a.w->get<ink::Stroke>(s)->outline);
    CHECK(same(done, ink::outline(*t.a.w, s)));
    CHECK(!t.b.w->has<ink::Unsettled>(s));
    const std::vector<std::byte>* whole = bytes_of(*t.b.w, final_b->outline);
    REQUIRE(whole);
    CHECK(t.b.down->blob_bytes == whole->size());
    Id once = ink::create(*t.a.w, pts, ink::Brush{});
    CHECK(same(done, ink::outline(*t.a.w, once)));
}

TEST_CASE("ink: a viewer whose payloads are late keeps drawing an earlier state of the stroke, never a mix, then takes the finished one whole") {
    Trio t(5);
    std::vector<ink::Sample> pts = pen(300);
    Id s = ink::begin(*t.a.w, ink::Brush{}, ink::Pen{}, Placement{}, t.node.root);
    std::vector<std::vector<Vec2>> drawn;
    auto seen_before = [&](const std::vector<Vec2>& v) { return std::any_of(drawn.begin(), drawn.end(), [&](const auto& d) { return same(d, v); }); };
    size_t i = 0;
    for (; i < 60; i += 6) {
        ink::add(*t.a.w, s, part(pts, i, 6));
        t.run(1);
        drawn.push_back(ink::outline(*t.a.w, s));
    }
    t.b.down->hold = true;
    size_t steps = 0, held_steps = 0;
    for (; i < 240; i += 6) {
        ink::add(*t.a.w, s, part(pts, i, 6));
        t.run(1);
        drawn.push_back(ink::outline(*t.a.w, s));
        std::vector<Vec2> there = ink::outline(*t.b.w, s);
        ++steps;
        held_steps += !same(there, drawn.back());
        CHECK(seen_before(there));
    }
    CHECK(held_steps > steps / 2);
    t.b.down->release();
    t.run(2);
    CHECK(same(ink::outline(*t.b.w, s), ink::outline(*t.a.w, s)));

    ink::add(*t.a.w, s, part(pts, 240, 60));
    t.run(3);
    std::vector<Vec2> before = ink::outline(*t.b.w, s);
    REQUIRE(same(before, ink::outline(*t.a.w, s)));
    t.b.down->hold = true;
    ink::end(*t.a.w, s);
    for (int k = 0; k < 10; ++k) {
        t.run(1);
        CHECK(same(ink::outline(*t.b.w, s), before));
        CHECK(t.b.w->get<ink::Stroke>(s)->complete == 0);
    }
    t.b.down->release();
    t.run(2);
    CHECK(t.b.w->get<ink::Stroke>(s)->complete == 1);
    CHECK(!t.b.w->has<ink::Unsettled>(s));
    CHECK(same(ink::outline(*t.b.w, s), ink::outline(*t.a.w, s)));
}

TEST_CASE("bounds: each device derives them from the shape it holds; a growing stroke's widen on a viewer as blocks arrive; never sent or saved") {
    Trio t(6);
    TypeId tb = t.node.w->type<Bounds>();
    CHECK((t.node.w->store().type(tb).flags & (kTypeNoSync | kTypeNoSave)) == (kTypeNoSync | kTypeNoSave));
    std::vector<ink::Sample> pts = pen(240);
    Id s = ink::begin(*t.a.w, ink::Brush{}, ink::Pen{}, Placement{}, t.node.root);
    Placement start = *t.a.w->get<Placement>(s);
    float widest = -INFINITY;
    size_t widened = 0;
    for (size_t i = 0; i < pts.size(); i += 6) {
        ink::add(*t.a.w, s, part(pts, i, 6));
        t.run(1);
        const Bounds* there = t.b.w->get<Bounds>(s);
        if (!there) continue;
        CHECK(there->max.x >= widest);
        widened += there->max.x > widest;
        widest = there->max.x;
    }
    CHECK(widened >= 5);
    // Drawing never moves the stroke; only its order key is given, once, in the step it was made.
    Placement now = *t.a.w->get<Placement>(s);
    CHECK(order::key_of(now) != 0);
    std::memset(now.order, 0, sizeof(now.order));
    CHECK(std::memcmp(&now, &start, sizeof(start)) == 0);
    ink::end(*t.a.w, s);
    t.run(6);
    for (World* w : {t.a.w.get(), t.b.w.get(), t.node.w.get()}) {
        Bounds want;
        REQUIRE(ink::bounds(*w, s, want));
        REQUIRE(w->get<Bounds>(s));
        CHECK(std::memcmp(w->get<Bounds>(s), &want, sizeof(want)) == 0);
        CHECK(w->get<WorldPlacement>(s)->bmax.x == doctest::Approx(want.max.x));
    }
    ScratchDir dir;
    {
        save::Saver saver(*t.node.w, dir.path, 12);
        saver.flush();
    }
    save::Loaded l = save::load(dir.path);
    REQUIRE(l.world);
    CHECK(!l.world->has<Bounds>(s));
    l.world->payloads().local = save::payload_reader(dir.path);
    board::Library lib(*l.world);
    lib.open();
    REQUIRE(l.world->get<Bounds>(s));
    CHECK(std::memcmp(l.world->get<Bounds>(s), t.node.w->get<Bounds>(s), sizeof(Bounds)) == 0);
}

TEST_CASE("ink: pen samples reach the node and are saved there; another iPad gets them only when it asks") {
    ScratchDir dir;
    Trio t(4);
    save::Saver saver(*t.node.w, dir.path, 77);
    std::vector<ink::Sample> pts = pen(150);
    ink::Pen tilted;
    tilted.tilt = true;
    for (size_t i = 0; i < pts.size(); ++i) pts[i].altitude = 0.9f + 0.001f * float(i), pts[i].azimuth = 2.f - 0.002f * float(i);
    Id s = ink::begin(*t.a.w, ink::Brush{}, tilted, Placement{}, t.node.root);
    std::vector<Hash128> on_b;
    for (size_t i = 0; i < pts.size(); i += 5) {
        ink::add(*t.a.w, s, part(pts, i, 5));
        t.run(1);
        if (const ink::Stroke* sm = t.b.w->get<ink::Stroke>(s); sm && sm->samples) on_b.push_back(sm->samples);
    }
    ink::end(*t.a.w, s);
    t.run(20);
    const ink::Stroke* on_node = t.node.w->get<ink::Stroke>(s);
    REQUIRE(on_node);
    CHECK(on_node->nsamples == pts.size());
    CHECK(t.node.w->payloads().get(on_node->samples));
    saver.flush();
    std::vector<std::byte> file;
    CHECK(save::payload_reader(dir.path)(on_node->samples, file));
    const ink::Stroke* sm_b = t.b.w->get<ink::Stroke>(s);
    REQUIRE(sm_b);
    on_b.push_back(sm_b->samples);
    REQUIRE(on_b.size() >= 3);
    for (Hash128 h : on_b) CHECK(!t.b.w->payloads().get(h));
    CHECK(ink::samples(*t.b.w, s).empty());
    t.run(6);
    std::vector<ink::Sample> got = ink::samples(*t.b.w, s);
    REQUIRE(got.size() == pts.size());
    for (size_t i = 0; i < pts.size(); ++i) {
        CHECK(std::fabs(got[i].x - pts[i].x) <= 1.f / 128 + 1e-4f);
        CHECK(std::fabs(got[i].altitude - pts[i].altitude) <= 1.f / 4096 + 1e-6f);
        CHECK(got[i].roll == 0);
    }
}

TEST_CASE("ink: a stroke still draws from its sealed blocks without its unsettled end; an end that does not read is ignored") {
    Board b;
    std::vector<ink::Sample> pts = pen(160);
    Id s = ink::begin(*b.w, ink::Brush{});
    for (size_t i = 0; i < pts.size(); i += 8) {
        ink::add(*b.w, s, part(pts, i, 8));
        b.w->step();
    }
    REQUIRE(b.w->get<ink::Stroke>(s)->noutline >= 2 * packed::kBlock);
    std::vector<Vec2> with_end = ink::outline(*b.w, s);
    ink::Unsettled bad = *b.w->get<ink::Unsettled>(s);
    bad.bytes[0] = 0xFF;
    b.w->set(s, bad);
    std::vector<Vec2> sealed_only = ink::outline(*b.w, s);
    CHECK(sealed_only.size() == b.w->get<ink::Stroke>(s)->noutline);
    CHECK(sealed_only.size() < with_end.size());
    bad.size = ink::kEndBytes + 1;
    b.w->set(s, bad);
    CHECK(same(ink::outline(*b.w, s), sealed_only));
    b.w->remove<ink::Unsettled>(s);
    CHECK(same(ink::outline(*b.w, s), sealed_only));
}

TEST_CASE("ink: an unsettled end is drawn only after the sealed blocks it follows; with older blocks held the sealed part is drawn alone") {
    Board b;
    std::vector<ink::Sample> pts = pen(300);
    Id s = ink::begin(*b.w, ink::Brush{});
    size_t i = 0;
    for (; b.w->get<ink::Stroke>(s)->noutline < 2 * packed::kBlock; i += 6) {
        ink::add(*b.w, s, part(pts, i, 6));
        b.w->step();
    }
    ink::Stroke older = *b.w->get<ink::Stroke>(s);
    for (; b.w->get<ink::Stroke>(s)->noutline < older.noutline + 2 * packed::kBlock; i += 6) {
        ink::add(*b.w, s, part(pts, i, 6));
        b.w->step();
    }
    ink::Unsettled newer_end = *b.w->get<ink::Unsettled>(s);
    b.w->set(s, older);
    b.w->remove<ink::Unsettled>(s);
    std::vector<Vec2> sealed_only = ink::outline(*b.w, s);
    REQUIRE(sealed_only.size() == older.noutline);
    b.w->set(s, newer_end);
    CHECK(same(ink::outline(*b.w, s), sealed_only));
}

TEST_CASE("ink: an outline payload that does not decode draws nothing, never its decoded part") {
    Board b;
    packed::State s;
    s.fields = ink::kPointFields;
    std::vector<std::byte> bytes;
    packed::begin(bytes, s);
    std::vector<Vec2> pts(40);
    for (int i = 0; i < 40; ++i) pts[size_t(i)] = {float(i), float(i % 3)};
    REQUIRE(packed::append(bytes, s, ink::point_schema(), 0, std::span<const Vec2>(pts)));
    bytes.push_back(std::byte(0x7F));
    ink::Stroke st;
    st.outline = b.w->payloads().put(bytes.data(), bytes.size(), b.w->step_number());
    st.complete = 1;
    Id id = b.w->create(b.root);
    b.w->set(id, st);
    CHECK(ink::outline(*b.w, id).empty());
    Bounds box;
    CHECK(!ink::bounds(*b.w, id, box));
}

TEST_CASE("ink: a copy made mid-draw is finished, not left live; deleting a stroke mid-draw leaves nothing behind") {
    Board b;
    std::vector<ink::Sample> pts = pen(160);
    Id s = ink::begin(*b.w, ink::Brush{}, ink::Pen{}, Placement{}, b.root);
    for (size_t i = 0; i < 100; i += 5) {
        ink::add(*b.w, s, part(pts, i, 5));
        b.w->step();
    }
    Id c = b.w->copy(s);
    b.w->step();
    REQUIRE(b.w->get<ink::Stroke>(c));
    CHECK(b.w->get<ink::Stroke>(c)->complete == 1);
    CHECK(!b.w->has<ink::Unsettled>(c));
    CHECK(!b.w->has<LiveSync>(c));
    CHECK(!b.w->has<ink::Unfinished>(c));
    size_t saved = b.w->get<ink::Stroke>(c)->nsamples;
    CHECK(same(ink::outline(*b.w, c), ink::outline(*b.w, ink::create(*b.w, part(pts, 0, saved), ink::Brush{}))));
    Hash128 outline = b.w->get<ink::Stroke>(s)->outline;
    b.w->destroy(s);
    for (int k = 0; k < 3; ++k) b.w->step();
    CHECK(!b.w->alive(s));
    CHECK(b.w->payloads().refs(outline) == 0);
}

TEST_CASE("ink: when the finished polygon no longer starts with the sealed blocks, the outline is packed anew and still correct") {
    Trio t(7);
    std::vector<ink::Sample> pts = pen(200);
    Id s = ink::begin(*t.a.w, ink::Brush{}, ink::Pen{}, Placement{}, t.node.root);
    for (size_t i = 0; i < pts.size(); i += 6) {
        ink::add(*t.a.w, s, part(pts, i, 6));
        t.run(1);
    }
    t.run(3);
    REQUIRE(t.a.w->get<ink::Stroke>(s)->noutline > 0);
    std::vector<std::byte> drawn = *bytes_of(*t.a.w, t.a.w->get<ink::Stroke>(s)->outline);
    ink::Brush wider;
    wider.size = 9;
    t.a.w->write<ink::Stroke>(s)->brush = wider;
    ink::end(*t.a.w, s);
    t.run(6);
    const ink::Stroke* done = t.b.w->get<ink::Stroke>(s);
    REQUIRE(done);
    REQUIRE(done->complete == 1);
    CHECK(!starts_with(*bytes_of(*t.b.w, done->outline), drawn));
    CHECK(same(ink::outline(*t.b.w, s), ink::outline(*t.a.w, ink::create(*t.a.w, pts, wider))));
}

TEST_CASE("ink: an unfinished stroke whose iPad went away for good is taken home by the node and finished from its saved samples") {
    sync::Timing timing{60, 2, 2};
    timing.pull_wait = 4;
    Board node;
    sync::Server server(*node.w, 13, timing);
    std::vector<ink::Sample> pts = pen(150);
    Id s;
    {
        auto w = test_world(0, size_t(1) << 30);
        sync::Client c(*w, 131, timing);
        auto [x, y] = sync::loop_pair();
        server.attach(std::move(x));
        c.connect(std::move(y));
        for (int k = 0; k < 6; ++k) node.w->step(), w->step();
        board::Library lib(*w);
        lib.open();
        s = ink::begin(*w, ink::Brush{}, ink::Pen{}, Placement{}, node.root);
        for (size_t i = 0; i < pts.size(); i += 6) {
            ink::add(*w, s, part(pts, i, 6));
            node.w->step(), w->step();
        }
        for (int k = 0; k < 20; ++k) node.w->step(), w->step();
    }
    REQUIRE(node.w->has<ink::Unfinished>(s));
    std::vector<std::string> notes;
    node.w->on_error = [&](const std::string& m) { notes.push_back(m); };
    for (int k = 0; k < 40 * 60 && node.w->has<ink::Unfinished>(s); ++k) node.w->step();
    REQUIRE(node.w->alive(s));
    CHECK(node.w->get<ink::Stroke>(s)->complete == 1);
    CHECK(authority_of(*node.w, s).device == kNodeDevice);
    CHECK(std::any_of(notes.begin(), notes.end(), [](const std::string& m) { return m.find("went away") != std::string::npos; }));
    size_t saved = node.w->get<ink::Stroke>(s)->nsamples;
    CHECK(same(ink::outline(*node.w, s), ink::outline(*node.w, ink::create(*node.w, part(pts, 0, saved), ink::Brush{}))));
}

TEST_CASE("ink: an unfinished stroke this device stopped drawing is finished from the samples it holds") {
    Board b;
    std::vector<ink::Sample> pts = pen(120);
    Id s = ink::begin(*b.w, ink::Brush{}, ink::Pen{}, Placement{}, b.root);
    ink::add(*b.w, s, pts);
    b.w->step();
    REQUIRE(b.w->get<ink::Stroke>(s)->outline);
    b.w->remove<ink::Input>(s);
    CHECK(b.w->get<ink::Stroke>(s)->complete == 0);
    b.w->step();
    CHECK(b.w->get<ink::Stroke>(s)->complete == 1);
    CHECK(!b.w->has<ink::Unsettled>(s));
    CHECK(!b.w->has<ink::Unfinished>(s));
    size_t kept_samples = pts.size() / packed::kBlock * packed::kBlock;
    CHECK(b.w->get<ink::Stroke>(s)->nsamples == kept_samples);
    Id once = ink::create(*b.w, part(pts, 0, kept_samples), ink::Brush{});
    CHECK(same(ink::outline(*b.w, s), ink::outline(*b.w, once)));
}

TEST_CASE("ink: the node finishes a stroke from the newest samples it keeps when the last version never arrived") {
    Board b;
    std::vector<ink::Sample> pts = pen(40);
    Id s = ink::begin(*b.w, ink::Brush{}, ink::Pen{}, Placement{}, b.root);
    ink::add(*b.w, s, pts);
    b.w->step();
    ink::Stroke kept = *b.w->get<ink::Stroke>(s);
    REQUIRE(kept.nsamples == 2 * packed::kBlock);
    std::vector<std::byte> on_disk = *b.w->payloads().get(kept.samples);
    ink::Stroke named = kept;
    named.samples = Hash128{7, 7};
    named.nsamples += packed::kBlock;
    b.w->set(s, named);
    b.w->step();
    b.w->remove<ink::Input>(s);
    b.w->payloads().sweep(b.w->step_number(), 0);
    REQUIRE(!b.w->payloads().get(kept.samples));
    b.w->payloads().local = [&](Hash128 h, std::vector<std::byte>& out) {
        if (h != kept.samples) return false;
        out = on_disk;
        return true;
    };
    b.w->step();
    const ink::Stroke* done = b.w->get<ink::Stroke>(s);
    REQUIRE(done);
    CHECK(done->complete == 1);
    CHECK(done->samples == kept.samples);
    CHECK(done->nsamples == kept.nsamples);
    CHECK(!b.w->has<ink::Unfinished>(s));
    CHECK(same(ink::outline(*b.w, s), ink::outline(*b.w, ink::create(*b.w, part(pts, 0, kept.nsamples), ink::Brush{}))));
}

TEST_CASE("ink: a stroke stopped before a whole block of samples is kept on the node as it was drawn, not removed") {
    Board b;
    std::vector<ink::Sample> pts = pen(int(packed::kBlock) - 4);
    Id s = ink::begin(*b.w, ink::Brush{}, ink::Pen{}, Placement{}, b.root);
    ink::add(*b.w, s, pts);
    b.w->step();
    REQUIRE(b.w->get<ink::Stroke>(s)->nsamples == 0);
    std::vector<Vec2> as_drawn = ink::outline(*b.w, s);
    REQUIRE(!as_drawn.empty());
    b.w->remove<ink::Input>(s);
    b.w->step();
    REQUIRE(b.w->alive(s));
    const ink::Stroke* done = b.w->get<ink::Stroke>(s);
    CHECK(done->complete == 1);
    CHECK(!done->samples);
    CHECK(!b.w->has<ink::Unsettled>(s));
    CHECK(!b.w->has<ink::Unfinished>(s));
    CHECK(same(ink::outline(*b.w, s), as_drawn));
}

TEST_CASE("ink: an unfinished stroke with nothing drawn anywhere is removed") {
    Board b;
    Id s = ink::begin(*b.w, ink::Brush{}, ink::Pen{}, Placement{}, b.root);
    b.w->step();
    b.w->remove<ink::Input>(s);
    b.w->remove<ink::Unsettled>(s);
    b.w->step();
    CHECK(!b.w->alive(s));
}

TEST_CASE("ink: an iPad back with a fresh world keeps its unfinished stroke and notes it; node code moves it home and the node "
          "finishes it; nothing is deleted") {
    sync::Timing timing{60, 2, 2};
    timing.pull_wait = 4;
    Board node;
    sync::Server server(*node.w, 9, timing);
    auto join = [&](sync::Client& c) {
        auto [x, y] = sync::loop_pair();
        server.attach(std::move(x));
        c.connect(std::move(y));
    };
    auto run = [&](World* pad, int n) {
        for (int k = 0; k < n; ++k) {
            node.w->step();
            if (pad) pad->step();
        }
    };
    std::vector<ink::Sample> pts = pen(150);
    Id s;
    {
        auto w = test_world(0, size_t(1) << 30);
        sync::Client c(*w, 91, timing);
        join(c);
        run(w.get(), 6);
        board::Library lib(*w);
        lib.open();
        s = ink::begin(*w, ink::Brush{}, ink::Pen{}, Placement{}, node.root);
        for (size_t i = 0; i < pts.size(); i += 6) {
            ink::add(*w, s, part(pts, i, 6));
            run(w.get(), 1);
        }
        run(w.get(), 20);
        REQUIRE(node.w->get<ink::Stroke>(s)->samples);
        REQUIRE(node.w->payloads().get(node.w->get<ink::Stroke>(s)->samples));
    }
    run(nullptr, 10);
    REQUIRE(node.w->alive(s));
    auto fresh = test_world(0, size_t(1) << 30);
    sync::Client again(*fresh, 91, timing);
    board::Library lib(*fresh);
    lib.open();
    std::vector<std::string> notes;
    fresh->on_error = [&](const std::string& m) { notes.push_back(m); };
    join(again);
    run(fresh.get(), 40);
    REQUIRE(node.w->alive(s));
    REQUIRE(fresh->alive(s));
    CHECK(authority_of(*node.w, s).device != kNodeDevice);
    CHECK(!fresh->move(s, kNodeDevice));
    REQUIRE(notes.size() == 1);
    CHECK(notes[0].find("left for code on the node") != std::string::npos);
    REQUIRE(node.w->move(s, kNodeDevice));
    run(fresh.get(), 40);
    CHECK(node.w->get<ink::Stroke>(s)->complete == 1);
    CHECK(fresh->get<ink::Stroke>(s)->complete == 1);
    CHECK(authority_of(*node.w, s).device == kNodeDevice);
    size_t saved = node.w->get<ink::Stroke>(s)->nsamples;
    CHECK(saved == pts.size() / packed::kBlock * packed::kBlock);
    Id once = ink::create(*node.w, part(pts, 0, saved), ink::Brush{});
    CHECK(same(ink::outline(*node.w, s), ink::outline(*node.w, once)));
}

TEST_CASE("ink: a stroke of any length keeps every sample in one payload") {
    Board b;
    std::vector<ink::Sample> pts = pen(20000);
    Id s = ink::begin(*b.w, ink::Brush{});
    ink::add(*b.w, s, pts);
    ink::end(*b.w, s);
    b.w->step();
    REQUIRE(b.w->get<ink::Stroke>(s)->complete == 1);
    std::vector<ink::Sample> back = ink::samples(*b.w, s);
    REQUIRE(back.size() == pts.size());
    CHECK(std::fabs(back.back().x - pts.back().x) <= 1.f / 128);
    CHECK(std::fabs(back.back().t - pts.back().t) <= 0.005f + std::fabs(pts.back().t) * 2.4e-7f);
    Id once = ink::create(*b.w, pts, ink::Brush{});
    CHECK(b.w->get<ink::Stroke>(s)->outline == b.w->get<ink::Stroke>(once)->outline);
}

TEST_CASE("text: laid out once by its owner when it changes, wrapped and aligned") {
    Board b;
    std::vector<std::byte> font = read_asset("fonts/InterVariable.ttf");
    REQUIRE(!font.empty());
    Hash128 f = text::add_font(*b.w, font.data(), font.size());
    Id t = text::create(*b.w, "Hello DaVinci", f, text::Style{20}, Placement{}, b.root);
    std::vector<text::Glyph> g = text::glyph_runs(*b.w, t).glyphs;
    REQUIRE(g.size() == 13);
    CHECK(g[1].x > g[0].x);
    CHECK(b.w->get<text::Text>(t)->extent.x > 50);

    text::Style narrow{20, 80};
    narrow.align = text::Align::Center;
    text::set_style(*b.w, t, narrow);
    b.w->step();
    std::vector<text::Glyph> w2 = text::glyph_runs(*b.w, t).glyphs;
    REQUIRE(w2.size() == 13);
    CHECK(w2.back().y > w2.front().y);
    CHECK(w2.front().x > 0);
    CHECK(text::get_text(*b.w, t) == "Hello DaVinci");
    text::set_text(*b.w, t, "Hi");
    b.w->step();
    CHECK(text::glyph_runs(*b.w, t).glyphs.size() == 2);
    b.w->system("late edit", [&](World& w) {
        if (text::get_text(w, t) == "Hi") text::set_text(w, t, "Hey");
    });
    b.w->step();
    b.w->step();
    CHECK(text::glyph_runs(*b.w, t).glyphs.size() == 3);
}

TEST_CASE("image and model: created from their files, sized from them") {
    Board b;
    uint8_t px[4 * 3 * 4];
    for (int i = 0; i < 48; ++i) px[i] = uint8_t(i * 5);
    std::vector<uint8_t> png;
    stbi_write_png_to_func([](void* ctx, void* data, int n) {
        auto* v = static_cast<std::vector<uint8_t>*>(ctx);
        v->insert(v->end(), static_cast<uint8_t*>(data), static_cast<uint8_t*>(data) + n);
    }, &png, 4, 3, 4, px, 16);
    Id img = image::create(*b.w, png.data(), png.size(), Placement{}, b.root);
    REQUIRE(img);
    CHECK(b.w->get<image::Image>(img)->width == 4);
    b.w->step();
    CHECK(b.w->get<Bounds>(img)->max.y == 3);
    std::vector<uint8_t> rgba;
    uint32_t iw, ih;
    REQUIRE(image::decode_rgba(*b.w->payloads().get(b.w->get<image::Image>(img)->encoded), rgba, iw, ih));
    CHECK(rgba[47] == px[47]);
    CHECK(!image::create(*b.w, "nope", 4));

    float tri[9] = {0, 0, 0, 1, 0, 0, 0, 2, 0};
    std::string b64;
    {
        static const char* k = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        auto* bytes = reinterpret_cast<const uint8_t*>(tri);
        for (size_t i = 0; i < sizeof(tri); i += 3) {
            uint32_t v = uint32_t(bytes[i]) << 16 | uint32_t(bytes[i + 1]) << 8 | bytes[i + 2];
            for (int s = 18; s >= 0; s -= 6) b64 += k[(v >> s) & 63];
        }
    }
    std::string gltf = R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":36,"uri":"data:application/octet-stream;base64,)" + b64 + R"("}],
      "bufferViews":[{"buffer":0,"byteLength":36}],
      "accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,2,0]}],
      "meshes":[{"primitives":[{"attributes":{"POSITION":0}}]}],
      "nodes":[{"mesh":0,"translation":[10,0,0]}],"scenes":[{"nodes":[0]}],"scene":0})";
    Id m = model::create(*b.w, gltf.data(), gltf.size(), Placement{}, b.root);
    REQUIRE(m);
    const model::Model* mm = b.w->get<model::Model>(m);
    CHECK(mm->triangles == 1);
    CHECK(mm->bmin.x == 10);
    CHECK(mm->bmax.y == 2);
}

TEST_CASE("video: playback follows the board's step rate, and loops or stops at the end") {
    Board b;
    b.w->set(b.root, StepRate{30});
    const char clip[] = "not decoded yet";
    Id v = video::create(*b.w, clip, sizeof(clip), Placement{}, b.root);
    REQUIRE(b.w->payloads().get(b.w->get<video::Video>(v)->source));
    video::play(*b.w, v, true);
    for (int i = 0; i < 15; ++i) b.w->step();
    CHECK(video::position(*b.w, v) == doctest::Approx(0.5));
    video::Video info = *b.w->get<video::Video>(v);
    info.duration = 1;
    b.w->set(v, info);
    for (int i = 0; i < 20; ++i) b.w->step();
    CHECK(!b.w->get<video::Video>(v)->playing);
    CHECK(video::position(*b.w, v) == doctest::Approx(1));
    video::seek(*b.w, v, 0);
    info = *b.w->get<video::Video>(v);
    info.loop = 1;
    b.w->set(v, info);
    video::play(*b.w, v, true);
    for (int i = 0; i < 45; ++i) b.w->step();
    CHECK(b.w->get<video::Video>(v)->playing);
    CHECK(video::position(*b.w, v) < 1);
}

TEST_CASE("board: opens ready with a root and step rate, keeps world placements current, retires timed elements") {
    Board b;
    REQUIRE(b.root);
    CHECK(b.w->has<Root>(b.root));
    CHECK(b.w->get<StepRate>(b.root)->hz == 60);
    Id parent = b.w->create(b.root);
    Placement pp;
    pp.pos = {10, 0, 0};
    b.w->set(parent, pp);
    Id child = b.w->create(parent);
    Placement cp;
    cp.pos = {5, 0, 0};
    b.w->set(child, cp);
    b.w->set(child, Bounds{{0, 0, 0}, {2, 1, 0}});
    b.w->step();
    REQUIRE(b.w->get<WorldPlacement>(child));
    CHECK(b.w->get<WorldPlacement>(child)->pos.x == 15);
    CHECK(b.w->get<WorldPlacement>(child)->bmax.x == 17);
    pp.rot = {0, 0, std::sin(float(M_PI) / 4), std::cos(float(M_PI) / 4)};
    b.w->set(parent, pp);
    b.w->step();
    CHECK(b.w->get<WorldPlacement>(child)->pos.x == doctest::Approx(10));
    CHECK(b.w->get<WorldPlacement>(child)->pos.y == doctest::Approx(5));

    Id temp = b.w->create(b.root);
    b.w->set(temp, life::Lifetime{b.w->step_number() + 3});
    for (int i = 0; i < 5; ++i) b.w->step();
    CHECK(!b.w->alive(temp));

    board::Library again(*b.w);
    CHECK(again.open() == b.root);
}

TEST_CASE("board: deleting a parent deletes the children this device owns; code can replace that") {
    Board b;
    Id parent = b.w->create(b.root);
    Id child = b.w->create(parent), grandchild = b.w->create(child);
    Id foreign = b.w->create(parent);
    b.w->set(foreign, Authority{7, 0, 1});
    b.w->step();
    b.w->destroy(parent);
    b.w->step();
    CHECK(!b.w->alive(child));
    CHECK(!b.w->alive(grandchild));
    REQUIRE(b.w->alive(foreign));
    CHECK(!b.w->parent(foreign));

    b.w->remove_observer("dv.parent_gone");
    std::vector<Id> heard;
    b.w->on<ParentGone>("keep orphans", [&](World&, Id c, const ParentGone&) { heard.push_back(c); });
    Id p2 = b.w->create(b.root), c2 = b.w->create(p2);
    b.w->step();
    b.w->destroy(p2);
    b.w->step();
    CHECK(b.w->alive(c2));
    CHECK(heard == std::vector<Id>{c2});
}

TEST_CASE("video: a step-rate change re-anchors playing videos, so positions do not jump") {
    Board b;
    const char clip[] = "x";
    Id v = video::create(*b.w, clip, sizeof(clip), Placement{}, b.root);
    video::play(*b.w, v, true);
    for (int i = 0; i < 60; ++i) b.w->step();
    double before = video::position(*b.w, v);
    CHECK(before == doctest::Approx(1));
    b.w->set(b.root, StepRate{30});
    for (int i = 0; i < 31; ++i) b.w->step();
    CHECK(video::position(*b.w, v) == doctest::Approx(before + 31.0 / 30));
}

TEST_CASE("board: a child moved elsewhere in the step its parent is deleted is kept") {
    Board b;
    Id group = b.w->create(b.root);
    Id kid = b.w->create(group);
    b.w->step();
    b.w->destroy(group);
    b.w->set_parent(kid, b.root);
    b.w->step();
    CHECK(b.w->alive(kid));
    CHECK(b.w->parent(kid) == b.root);
}

TEST_CASE("board: an iPad opens its library before joining; types bind on join, and text waits for its font") {
    sync::Timing timing{60, 2, 2};
    Board node;
    sync::Server server(*node.w, 5, timing);
    std::vector<std::byte> font = read_asset("fonts/InterVariable.ttf");
    font.resize(font.size() + 4);
    Hash128 f = text::add_font(*node.w, font.data(), font.size());
    Id parent = node.w->create(node.root);
    Placement pp;
    pp.pos = {10, 0, 0};
    node.w->set(parent, pp);
    Id stroke = ink::create(*node.w, pen(30), ink::Brush{}, ink::Pen{}, Placement{}, parent);
    std::unique_ptr<World> pad = test_world(0, size_t(1) << 30);
    sync::Client client(*pad, 11, timing);
    board::Library lib(*pad);
    lib.open();
    std::vector<std::string> errors;
    pad->on_error = [&](const std::string& m) { errors.push_back(m); };
    auto [x, y] = sync::loop_pair();
    server.attach(std::move(x));
    client.connect(std::move(y));
    auto run = [&](int n) {
        for (int i = 0; i < n; ++i) {
            node.w->step();
            pad->step();
        }
    };
    run(6);
    REQUIRE(client.joined());
    REQUIRE(pad->alive(stroke));
    REQUIRE(pad->get<WorldPlacement>(stroke));
    CHECK(pad->get<WorldPlacement>(stroke)->pos.x == 10);
    ink::outline(*pad, stroke);
    run(2);
    CHECK(ink::outline(*pad, stroke).size() == node.w->get<ink::Stroke>(stroke)->noutline);
    Id t = text::create(*pad, "Hi", f, text::Style{20}, Placement{}, node.root);
    CHECK(text::glyph_runs(*pad, t).glyphs.empty());
    run(6);
    CHECK(text::glyph_runs(*pad, t).glyphs.size() == 2);
    CHECK(errors.empty());
}

TEST_CASE("video: an iPad reads positions from the board step, not from its own step count") {
    sync::Timing timing{60, 2, 2};
    Board node;
    sync::Server server(*node.w, 6, timing);
    std::unique_ptr<World> pad = test_world(0, size_t(1) << 30);
    sync::Client client(*pad, 12, timing);
    board::Library lib(*pad);
    lib.open();
    for (int i = 0; i < 50; ++i) pad->step();
    auto [x, y] = sync::loop_pair();
    server.attach(std::move(x));
    client.connect(std::move(y));
    auto run = [&](int n) {
        for (int i = 0; i < n; ++i) {
            node.w->step();
            pad->step();
        }
    };
    run(6);
    const char clip[] = "x";
    Id v = video::create(*node.w, clip, sizeof(clip), Placement{}, node.root);
    video::play(*node.w, v, true);
    run(30);
    REQUIRE(pad->get<video::Video>(v));
    CHECK(video::position(*pad, v) == doctest::Approx(video::position(*node.w, v)));
    for (int i = 0; i < 100; ++i) pad->step();
    CHECK(video::position(*pad, v) == doctest::Approx(video::position(*node.w, v)));
}

TEST_CASE("text: a variable font lays out at the weight the style asks for") {
    Board b;
    std::vector<std::byte> font = read_asset("fonts/InterVariable.ttf");
    Hash128 f = text::add_font(*b.w, font.data(), font.size());
    text::Style regular{40};
    text::Style bold = regular;
    bold.weight = 800;
    Id r = text::create(*b.w, "Weight", f, regular), w = text::create(*b.w, "Weight", f, bold);
    CHECK(b.w->get<text::Text>(w)->extent.x > b.w->get<text::Text>(r)->extent.x);
}
