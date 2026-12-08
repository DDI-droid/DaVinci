#include <doctest/doctest.h>

#include <cmath>
#include <fstream>
#include <iterator>

#include "davinci/lib/board.hpp"
#include "davinci/lib/freehand.hpp"
#include "davinci/payloads.hpp"
#include "davinci/sync_client.hpp"
#include "davinci/sync_server.hpp"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

using namespace dv;

namespace {

std::vector<Vec3> wavy(int n) {
    std::vector<Vec3> pts;
    for (int i = 0; i < n; ++i) pts.push_back({float(i) * 3.0f, std::sin(float(i) * 0.2f) * 20.0f, 0.4f + 0.3f * std::sin(float(i) * 0.05f)});
    return pts;
}

std::vector<std::byte> read_asset(const char* name) {
    std::ifstream f(std::string(DV_ASSETS_DIR) + "/" + name, std::ios::binary);
    std::vector<char> c((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::vector<std::byte> out(c.size());
    std::memcpy(out.data(), c.data(), c.size());
    return out;
}

struct Board {
    std::unique_ptr<World> w = World::create(0, size_t(1) << 30);
    board::Library lib{*w};
    Id root = lib.open();
};

size_t chunks_of(World& w, Id s) {
    size_t n = 0;
    w.children(s, [&](Id c) { n += w.has<ink::Chunk>(c); });
    return n;
}

bool same(const std::vector<Vec2>& a, const std::vector<Vec2>& b) {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(Vec2)) == 0;
}

} // namespace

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

TEST_CASE("ink: a finished stroke stores only its outline, once") {
    Board b;
    Id s = ink::create(*b.w, wavy(60), ink::Brush{}, Placement{}, b.root);
    const ink::Stroke* st = b.w->get<ink::Stroke>(s);
    REQUIRE(st);
    CHECK(st->complete == 1);
    CHECK(ink::outline(*b.w, s).size() == st->noutline);
    CHECK(b.w->get<Placement>(s)->bmax.x > 100);
}

TEST_CASE("ink: drawn live, settled outline points become chunks; ending stores the same outline as a stroke made at once") {
    Board b;
    std::vector<Vec3> pts = wavy(160);
    ink::Brush brush;
    Id s = ink::begin(*b.w, brush, Placement{}, b.root);
    freehand::Options o;
    o.size = brush.size;
    o.thinning = brush.thinning;
    o.smoothing = brush.smoothing;
    o.streamline = brush.streamline;
    freehand::Live reference(o);
    std::vector<Vec2> expect;
    for (size_t i = 0; i < pts.size(); i += 7) {
        size_t n = std::min<size_t>(7, pts.size() - i);
        ink::add(*b.w, s, std::span<const Vec3>(pts.data() + i, n));
        b.w->step();
        expect = reference.frame(std::span<const Vec3>(pts.data(), i + n));
    }
    CHECK(chunks_of(*b.w, s) >= 2);
    CHECK(same(ink::outline(*b.w, s), expect));
    CHECK(b.w->get<ink::Input>(s)->shaped == pts.size());
    ink::end(*b.w, s);
    b.w->step();
    b.w->step();
    CHECK(chunks_of(*b.w, s) == 0);
    CHECK(!b.w->has<ink::Tail>(s));
    CHECK(!b.w->has<ink::Input>(s));
    REQUIRE(b.w->get<ink::Stroke>(s)->complete == 1);
    Id once = ink::create(*b.w, pts, brush);
    CHECK(b.w->get<ink::Stroke>(s)->outline == b.w->get<ink::Stroke>(once)->outline);
}

TEST_CASE("ink: samples beyond one block between steps go into sealed blocks, are shaped, and are kept once finished") {
    Board b;
    std::vector<Vec3> pts = wavy(int(ink::kBlock) * 3 + 17);
    Id s = ink::begin(*b.w, ink::Brush{});
    ink::add(*b.w, s, pts);
    CHECK(b.w->get<ink::PenBlocks>(s)->count == 3);
    CHECK(b.w->get<ink::Input>(s)->count == 17);
    ink::end(*b.w, s);
    b.w->step();
    REQUIRE(b.w->has<ink::PenBlocks>(s));
    CHECK(b.w->get<ink::PenBlocks>(s)->earlier_count == pts.size());
    CHECK(b.w->get<ink::PenBlocks>(s)->count == 0);
    Id once = ink::create(*b.w, pts, ink::Brush{});
    CHECK(b.w->get<ink::Stroke>(s)->outline == b.w->get<ink::Stroke>(once)->outline);
}

TEST_CASE("ink: the shaping system can be replaced on one board; unshaped samples are kept and reported, never looped on") {
    Board b;
    int ran = 0;
    std::vector<std::string> errors;
    b.w->on_error = [&](const std::string& m) { errors.push_back(m); };
    b.w->replace_system("dv.ink.shape", [&](World&) { ++ran; });
    Id s = ink::begin(*b.w, ink::Brush{});
    ink::add(*b.w, s, wavy(40));
    b.w->step();
    CHECK(ran == 1);
    CHECK(chunks_of(*b.w, s) == 0);
    CHECK(b.w->get<ink::Tail>(s)->count == 0);
    CHECK(errors.empty());
    for (int i = 0; i < 3; ++i) b.w->step();
    ink::add(*b.w, s, wavy(int(ink::kBlock) * 4));
    CHECK(b.w->get<ink::PenBlocks>(s)->count == 4);
    REQUIRE(errors.size() == 1);
    CHECK(errors[0].find("not being shaped") != std::string::npos);
    b.w->enable_system("dv.ink.shape", false);
    ink::add(*b.w, s, wavy(10));
    CHECK(errors.size() == 1);
}

TEST_CASE("ink: another iPad draws a live stroke from its chunks and tail, never reshaping or fetching") {
    sync::Timing timing{60, 2, 2};
    Board node;
    sync::Server server(*node.w, 3, timing);
    struct Pad {
        std::unique_ptr<World> w = World::create(0, size_t(1) << 30, RecordIndex::Hashed);
        std::unique_ptr<sync::Client> c;
    } a, bp;
    a.c = std::make_unique<sync::Client>(*a.w, 1, timing);
    bp.c = std::make_unique<sync::Client>(*bp.w, 2, timing);
    for (auto* pad : {&a, &bp}) {
        auto [x, y] = sync::loop_pair();
        server.attach(std::move(x));
        pad->c->connect(std::move(y));
    }
    auto run = [&](int n) {
        for (int i = 0; i < n; ++i) {
            node.w->step();
            a.w->step();
            bp.w->step();
        }
    };
    run(6);
    board::Library la(*a.w), lb(*bp.w);
    la.open();
    lb.open();
    std::vector<Vec3> pts = wavy(120);
    Id s = ink::begin(*a.w, ink::Brush{}, Placement{}, node.root);
    for (size_t i = 0; i < 90; i += 6) {
        ink::add(*a.w, s, std::span<const Vec3>(pts.data() + i, 6));
        run(1);
    }
    run(8);
    REQUIRE(bp.w->alive(s));
    CHECK(chunks_of(*bp.w, s) >= 1);
    CHECK(!bp.w->has<ink::Input>(s));
    std::vector<Vec2> here = ink::outline(*a.w, s), there = ink::outline(*bp.w, s);
    REQUIRE(!there.empty());
    CHECK(same(here, there));
    CHECK(bp.w->payloads().count() == 0);
    ink::add(*a.w, s, std::span<const Vec3>(pts.data() + 90, 30));
    ink::end(*a.w, s);
    run(8);
    const ink::Stroke* seen = bp.w->get<ink::Stroke>(s);
    REQUIRE(seen);
    REQUIRE(seen->complete == 1);
    CHECK(chunks_of(*bp.w, s) == 0);
    CHECK(bp.w->payloads().get(seen->outline));
    CHECK(same(ink::outline(*bp.w, s), ink::outline(*a.w, s)));
}

TEST_CASE("text: laid out once by its owner when it changes, wrapped and aligned") {
    Board b;
    std::vector<std::byte> font = read_asset("fonts/InterVariable.ttf");
    REQUIRE(!font.empty());
    Hash128 f = text::add_font(*b.w, font.data(), font.size());
    Id t = text::create(*b.w, "Hello DaVinci", f, text::Style{20}, Placement{}, b.root);
    std::vector<text::Glyph> g = text::glyphs(*b.w, t);
    REQUIRE(g.size() == 13);
    CHECK(g[1].x > g[0].x);
    CHECK(b.w->get<text::Text>(t)->extent.x > 50);

    text::Style narrow{20, 80};
    narrow.align = text::Align::Center;
    text::set_style(*b.w, t, narrow);
    b.w->step();
    std::vector<text::Glyph> w2 = text::glyphs(*b.w, t);
    REQUIRE(w2.size() == 13);
    CHECK(w2.back().y > w2.front().y);
    CHECK(w2.front().x > 0);
    CHECK(text::get_text(*b.w, t) == "Hello DaVinci");
    text::set_text(*b.w, t, "Hi");
    b.w->step();
    CHECK(text::glyphs(*b.w, t).size() == 2);
    b.w->system("late edit", [&](World& w) {
        if (text::get_text(w, t) == "Hi") text::set_text(w, t, "Hey");
    });
    b.w->step();
    b.w->step();
    CHECK(text::glyphs(*b.w, t).size() == 3);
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
    CHECK(b.w->get<Placement>(img)->bmax.y == 3);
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
    cp.bmin = {0, 0, 0};
    cp.bmax = {2, 1, 0};
    b.w->set(child, cp);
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
    Id stroke = ink::create(*node.w, wavy(30), ink::Brush{}, Placement{}, parent);
    std::unique_ptr<World> pad = World::create(0, size_t(1) << 30, RecordIndex::Hashed);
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
    CHECK(text::glyphs(*pad, t).empty());
    run(6);
    CHECK(text::glyphs(*pad, t).size() == 2);
    CHECK(errors.empty());
}

TEST_CASE("ink: a stroke of any length keeps every sample; a full list of blocks folds into one payload") {
    Board b;
    std::vector<Vec3> pts = wavy(int(ink::kBlock * (ink::kBlocks + 6)) + 5);
    Id s = ink::begin(*b.w, ink::Brush{});
    ink::add(*b.w, s, pts);
    const ink::PenBlocks* pb = b.w->get<ink::PenBlocks>(s);
    REQUIRE(pb);
    CHECK(pb->earlier_count == uint64_t(ink::kBlock) * ink::kBlocks);
    CHECK(pb->count == 6);
    CHECK(b.w->get<ink::Input>(s)->count == 5);
    ink::end(*b.w, s);
    b.w->step();
    REQUIRE(b.w->get<ink::Stroke>(s)->complete == 1);
    Id once = ink::create(*b.w, pts, ink::Brush{});
    CHECK(b.w->get<ink::Stroke>(s)->outline == b.w->get<ink::Stroke>(once)->outline);
}

TEST_CASE("ink: a stroke still draws from its chunks without a tail; tail counts that do not fit are ignored") {
    Board b;
    std::vector<Vec3> pts = wavy(160);
    Id s = ink::begin(*b.w, ink::Brush{});
    for (size_t i = 0; i < pts.size(); i += 8) {
        ink::add(*b.w, s, std::span<const Vec3>(pts.data() + i, std::min<size_t>(8, pts.size() - i)));
        b.w->step();
    }
    REQUIRE(chunks_of(*b.w, s) >= 2);
    std::vector<Vec2> with_tail = ink::outline(*b.w, s);
    ink::Tail bad = *b.w->get<ink::Tail>(s);
    bad.left = bad.count + 5;
    b.w->set(s, bad);
    std::vector<Vec2> chunks_only = ink::outline(*b.w, s);
    CHECK(!chunks_only.empty());
    CHECK(chunks_only.size() < with_tail.size());
    b.w->remove<ink::Tail>(s);
    CHECK(same(ink::outline(*b.w, s), chunks_only));
}

TEST_CASE("ink: a stroke this device was drawing when it stopped is finished once it joins a board") {
    Board b;
    Id s = ink::begin(*b.w, ink::Brush{}, Placement{}, b.root);
    ink::add(*b.w, s, wavy(120));
    b.w->step();
    REQUIRE(chunks_of(*b.w, s) >= 1);
    b.w->remove<ink::Input>(s);
    b.w->step();
    CHECK(b.w->get<ink::Stroke>(s)->complete == 0);
    b.w->emit(b.root, BoardJoined{});
    b.w->step();
    CHECK(b.w->get<ink::Stroke>(s)->complete == 1);
    CHECK(chunks_of(*b.w, s) == 0);
    CHECK(!ink::outline(*b.w, s).empty());
}

TEST_CASE("video: an iPad reads positions from the board step, not from its own step count") {
    sync::Timing timing{60, 2, 2};
    Board node;
    sync::Server server(*node.w, 6, timing);
    std::unique_ptr<World> pad = World::create(0, size_t(1) << 30, RecordIndex::Hashed);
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

TEST_CASE("ink: pen samples reach the node and are saved there; another iPad gets them only when it asks") {
    sync::Timing timing{60, 2, 2};
    timing.pull_wait = 4;
    Board node;
    sync::Server server(*node.w, 5, timing);
    struct Pad {
        std::unique_ptr<World> w = World::create(0, size_t(1) << 30, RecordIndex::Hashed);
        std::unique_ptr<sync::Client> c;
    } a, bp;
    a.c = std::make_unique<sync::Client>(*a.w, 21, timing);
    bp.c = std::make_unique<sync::Client>(*bp.w, 22, timing);
    for (auto* pad : {&a, &bp}) {
        auto [x, y] = sync::loop_pair();
        server.attach(std::move(x));
        pad->c->connect(std::move(y));
    }
    auto run = [&](int n) {
        for (int i = 0; i < n; ++i) {
            node.w->step();
            a.w->step();
            bp.w->step();
        }
    };
    run(6);
    board::Library la(*a.w), lb(*bp.w);
    la.open();
    lb.open();
    std::vector<Vec3> pts = wavy(int(ink::kBlock) * 2 + 10);
    Id s = ink::begin(*a.w, ink::Brush{}, Placement{}, node.root);
    ink::add(*a.w, s, pts);
    ink::end(*a.w, s);
    run(20);
    const ink::PenBlocks* on_node = node.w->get<ink::PenBlocks>(s);
    REQUIRE(on_node);
    CHECK(on_node->earlier_count == pts.size());
    CHECK(node.w->payloads().get(on_node->earlier));
    const ink::PenBlocks* on_b = bp.w->get<ink::PenBlocks>(s);
    REQUIRE(on_b);
    CHECK(!bp.w->payloads().get(on_b->earlier));
    bp.c->want(on_b->earlier);
    run(6);
    CHECK(bp.w->payloads().get(on_b->earlier));
}
