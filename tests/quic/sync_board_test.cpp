// The board library's elements over real sync: ink drawn on an iPad, strokes left unfinished, text, and video, between an iPad's tree and the main node's copy.
#if defined(__linux__)
#include <dirent.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "assets.hpp"
#include "davinci/hid.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/input_device.hpp"
#include "davinci/lib/order.hpp"
#include "davinci/packed.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/colour.hpp"
#include "davinci/render/description.hpp"
#include "davinci/save.hpp"
#include "forest.hpp"
#include "scratch_dir.hpp"

namespace quic_test {
namespace {

using dv::Id;
using dv::World;
namespace ink = dv::ink;

// Synthetic pen samples at the Pencil's 240 Hz.
std::vector<ink::Sample> pen(int n) {
    std::vector<ink::Sample> out;
    for (int i = 0; i < n; ++i)
        out.push_back({float(i) * 3.0f, std::sin(float(i) * 0.2f) * 20.0f, 0.4f + 0.3f * std::sin(float(i) * 0.05f), float(i) * 1000.f / 240.f});
    return out;
}

std::span<const ink::Sample> part(const std::vector<ink::Sample>& s, size_t at, size_t n) {
    return std::span<const ink::Sample>(s).subspan(at, std::min(n, s.size() - at));
}

bool same(const std::vector<dv::Vec2>& a, const std::vector<dv::Vec2>& b) {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(dv::Vec2)) == 0;
}

// What a world holds of a stroke, for a failure to say.
std::string stroke_text(World& w, Id s) {
    const ink::Stroke* st = w.alive(s) ? w.get<ink::Stroke>(s) : nullptr;
    if (!st) return "no stroke";
    char text[200];
    std::snprintf(text, sizeof(text), "complete %u, unfinished %d, %u samples %s, outline %016llx", unsigned(st->complete), int(w.has<ink::Unfinished>(s)),
                  unsigned(st->nsamples), w.payloads().get(st->samples) ? "held" : "missing", (unsigned long long)st->outline.lo);
    return text;
}

size_t children_of(World& w, Id s) {
    size_t n = 0;
    w.children(s, [&](Id) { ++n; });
    return n;
}

// The main node with its board open, and an iPad that opened its own library before it joined.
struct Board {
    Machine main = main_node("n4-main");
    dv::board::Library library{*main.world};
    Id root = library.open();
    Machine x = joining("n4-x", dv::MachineKind::IPad, main);
    std::unique_ptr<dv::board::Library> x_library = open(*x.world);
    Forest forest{main, {&x}};
    Id xe = join(forest, x);

    static std::unique_ptr<dv::board::Library> open(World& w) {
        auto lib = std::make_unique<dv::board::Library>(w);
        lib->open();
        return lib;
    }
    World& w() { return *main.world; }
    World& xw() { return *x.world; }
};

TEST_CASE("sync: an iPad's stroke reaches the main node as it is drawn and finished it is whole and identical there; samples are saved there; bounds are derived on each side") {
    ScratchDir dir;
    Board b;
    World& w = b.w();
    World& xw = b.xw();
    dv::save::Saver saver(w, dir.path, 77);
    std::vector<ink::Sample> pts = pen(240);
    const Id s = ink::begin(xw, ink::Brush{}, ink::Pen{}, dv::Placement{}, b.xe);
    // Settled points extend the outline in sealed blocks as the iPad draws.
    std::vector<dv::Hash128> seen;
    for (size_t i = 0; i < 180; i += 6) {
        ink::add(xw, s, part(pts, i, 6));
        b.forest.run(1);
        if (const ink::Stroke* st = w.alive(s) ? w.get<ink::Stroke>(s) : nullptr; st && st->outline && (seen.empty() || seen.back() != st->outline))
            seen.push_back(st->outline);
    }
    REQUIRE(b.forest.until([&] { return w.alive(s) && same(ink::outline(w, s), ink::outline(xw, s)); }));
    CHECK(seen.size() >= 3);
    CHECK(w.parent(s) == b.xe);
    CHECK(children_of(w, s) == 0);
    CHECK(!w.has<ink::Input>(s));
    CHECK(w.has<ink::Unsettled>(s));
    CHECK(w.has<ink::Unfinished>(s));

    // Finished, the main node's copy is the iPad's stroke, whole.
    ink::add(xw, s, part(pts, 180, 60));
    ink::end(xw, s);
    REQUIRE(b.forest.until([&] {
        const ink::Stroke* done = w.get<ink::Stroke>(s);
        return done && done->complete == 1 && done->outline == xw.get<ink::Stroke>(s)->outline && w.payloads().get(done->outline);
    }));
    CHECK(same(ink::outline(w, s), ink::outline(xw, s)));
    CHECK(!w.has<ink::Unsettled>(s));
    CHECK(!w.has<ink::Unfinished>(s));
    CHECK(same(ink::outline(w, s), ink::outline(xw, ink::create(xw, pts, ink::Brush{}))));

    // Its samples are on the main node and saved there.
    const ink::Stroke* on_main = w.get<ink::Stroke>(s);
    CHECK(on_main->nsamples == pts.size());
    REQUIRE(b.forest.until([&] { return w.payloads().get(w.get<ink::Stroke>(s)->samples) != nullptr; }));
    saver.flush();
    std::vector<std::byte> file;
    CHECK(dv::save::payload_reader(dir.path)(w.get<ink::Stroke>(s)->samples, file));

    // Bounds are never sent: each side derives them from the shape it holds.
    CHECK((w.store().type(w.type<dv::Bounds>()).flags & dv::kTypeNoSync) != 0);
    b.forest.run(6);
    for (World* world : {&w, &xw}) {
        dv::Bounds want;
        REQUIRE(ink::bounds(*world, s, want));
        REQUIRE(world->get<dv::Bounds>(s));
        CHECK(std::memcmp(world->get<dv::Bounds>(s), &want, sizeof(want)) == 0);
    }
}

TEST_CASE("sync: when the finished polygon no longer starts with the sealed blocks the outline is packed anew and reaches the main node correct") {
    Board b;
    World& w = b.w();
    World& xw = b.xw();
    std::vector<ink::Sample> pts = pen(200);
    const Id s = ink::begin(xw, ink::Brush{}, ink::Pen{}, dv::Placement{}, b.xe);
    for (size_t i = 0; i < pts.size(); i += 6) {
        ink::add(xw, s, part(pts, i, 6));
        b.forest.run(1);
    }
    REQUIRE(xw.get<ink::Stroke>(s)->noutline > 0);
    const auto* outline = xw.payloads().get(xw.get<ink::Stroke>(s)->outline);
    const std::vector<std::byte> drawn(outline->begin(), outline->end());
    ink::Brush wider;
    wider.size = 9;
    xw.write<ink::Stroke>(s)->brush = wider;
    ink::end(xw, s);
    REQUIRE(b.forest.until([&] {
        const ink::Stroke* done = w.get<ink::Stroke>(s);
        return done && done->complete == 1 && w.payloads().get(done->outline);
    }));
    const auto& there = *w.payloads().get(w.get<ink::Stroke>(s)->outline);
    CHECK(!(there.size() >= drawn.size() && std::equal(drawn.begin(), drawn.end(), there.begin())));
    CHECK(same(ink::outline(w, s), ink::outline(xw, ink::create(xw, pts, wider))));
}

TEST_CASE("sync: a stroke an iPad begins between two steps and cancels before it has applied the main node's step with it is gone on both sides, and stays gone") {
    Board b;
    World& w = b.w();
    World& xw = b.xw();
    b.forest.run(10);
    const std::vector<ink::Sample> pts = pen(6);
    const Id s = ink::begin(xw, ink::Brush{}, ink::Pen{}, dv::Placement{}, b.xe);
    ink::add(xw, s, pts);
    xw.step();
    REQUIRE(wait_until(
        [&] {
            w.step();
            return w.alive(s);
        },
        kJoinMs));

    xw.destroy(s);
    b.forest.run(10);
    REQUIRE(b.forest.until([&] { return b.x.sync->outbox() == 0; }));
    b.forest.run(60);
    CHECK_FALSE(xw.alive(s));
    CHECK_FALSE(w.alive(s));
}

TEST_CASE("sync: the main node writes nothing of its own to a stroke, a text or a video that arrives from an iPad; each has the order key the iPad gave it") {
    Board b;
    World& w = b.w();
    World& xw = b.xw();
    const std::vector<std::byte> font = read_asset("fonts/InterVariable.ttf");
    const dv::Hash128 f = dv::text::add_font(w, font.data(), font.size());
    b.forest.run(10);
    const std::vector<ink::Sample> pts = pen(30);
    const char clip[] = "x";
    const std::vector<Id> made = {ink::begin(xw, ink::Brush{}, ink::Pen{}, dv::Placement{}, b.xe), ink::create(xw, pts, ink::Brush{}, ink::Pen{}, dv::Placement{}, b.xe),
                                  dv::text::create(xw, "Hi", f, dv::text::Style{20}, dv::Placement{}, b.xe),
                                  dv::video::create(xw, clip, sizeof(clip), dv::Placement{}, b.xe)};
    REQUIRE(b.forest.until([&] { return std::all_of(made.begin(), made.end(), [&](Id id) { return w.alive(id); }); }));
    b.forest.run(60);
    for (size_t i = 0; i < made.size(); ++i) {
        CAPTURE(i);
        CHECK_FALSE(w.has<dv::MainChanges>(made[i]));
        const dv::Placement* here = xw.get<dv::Placement>(made[i]);
        const dv::Placement* there = w.get<dv::Placement>(made[i]);
        REQUIRE((here && there));
        CHECK(dv::order::key_of(*here) != 0);
        CHECK(dv::order::key_of(*there) == dv::order::key_of(*here));
    }
}

TEST_CASE("sync: an iPad's unfinished stroke stays in its tree untouched by the main node until main-node code moves it into the main node's own tree; there it is finished from the samples the main node holds") {
    Machine main = main_node("n4-main");
    World& w = *main.world;
    dv::board::Library library(w);
    const Id root = library.open();
    std::vector<ink::Sample> pts = pen(150);
    Id s;
    {
        Machine x = joining("n4-x", dv::MachineKind::IPad, main);
        dv::board::Library x_library(*x.world);
        x_library.open();
        Forest forest{main, {&x}};
        const Id xe = join(forest, x);
        s = ink::begin(*x.world, ink::Brush{}, ink::Pen{}, dv::Placement{}, xe);
        for (size_t i = 0; i < pts.size(); i += 6) {
            ink::add(*x.world, s, part(pts, i, 6));
            forest.run(1);
        }
        REQUIRE(forest.until([&] {
            const ink::Stroke* st = w.alive(s) ? w.get<ink::Stroke>(s) : nullptr;
            const ink::Stroke* mine = x.world->get<ink::Stroke>(s);
            return st && st->samples == mine->samples && w.payloads().get(st->samples);
        }));
    }
    for (int k = 0; k < 600; ++k) w.step();
    REQUIRE(w.alive(s));
    CHECK(w.has<ink::Unfinished>(s));
    CHECK(w.get<ink::Stroke>(s)->complete == 0);

    REQUIRE(w.set_parent(s, root));
    for (int k = 0; k < 600 && w.has<ink::Unfinished>(s); ++k) w.step();
    REQUIRE(w.alive(s));
    CHECK(w.get<ink::Stroke>(s)->complete == 1);
    const size_t saved = w.get<ink::Stroke>(s)->nsamples;
    CHECK(saved > 0);
    CHECK(same(ink::outline(w, s), ink::outline(w, ink::create(w, part(pts, 0, saved), ink::Brush{}))));
}

TEST_CASE("sync: an iPad back with a fresh world finishes its unfinished stroke from the samples the main node kept, and the main node gets it finished") {
    Machine main = main_node("n4-main");
    World& w = *main.world;
    dv::board::Library library(w);
    library.open();
    std::vector<ink::Sample> pts = pen(150);
    Id s, xe;
    {
        Machine x = joining("n4-x", dv::MachineKind::IPad, main);
        dv::board::Library x_library(*x.world);
        x_library.open();
        Forest forest{main, {&x}};
        xe = join(forest, x);
        s = ink::begin(*x.world, ink::Brush{}, ink::Pen{}, dv::Placement{}, xe);
        for (size_t i = 0; i < pts.size(); i += 6) {
            ink::add(*x.world, s, part(pts, i, 6));
            forest.run(1);
        }
        REQUIRE(forest.until([&] {
            const ink::Stroke* st = w.alive(s) ? w.get<ink::Stroke>(s) : nullptr;
            const ink::Stroke* mine = x.world->get<ink::Stroke>(s);
            return st && st->samples == mine->samples && w.payloads().get(st->samples);
        }));
    }
    for (int k = 0; k < 10; ++k) w.step();

    Machine again = joining("n4-x", dv::MachineKind::IPad, main);
    dv::board::Library x_library(*again.world);
    x_library.open();
    std::vector<std::string> notes;
    again.world->on_error = [&](const std::string& m) { notes.push_back(m); };
    Forest forest{main, {&again}};
    CHECK(join(forest, again) == xe);
    INFO("on the iPad: " << stroke_text(*again.world, s) << "; on the main node: " << stroke_text(w, s) << "; the iPad noted " << notes.size() << (notes.empty() ? "" : ": " + notes.back()));
    REQUIRE(forest.until([&] {
        const ink::Stroke* here = again.world->alive(s) ? again.world->get<ink::Stroke>(s) : nullptr;
        const ink::Stroke* there = w.get<ink::Stroke>(s);
        return here && here->complete == 1 && there && there->complete == 1 && there->outline == here->outline;
    }));
    CHECK(again.world->parent(s) == xe);
    const size_t saved = w.get<ink::Stroke>(s)->nsamples;
    CHECK(saved == pts.size() / dv::packed::kBlock * dv::packed::kBlock);
    CHECK(same(ink::outline(w, s), ink::outline(w, ink::create(w, part(pts, 0, saved), ink::Brush{}))));
}

TEST_CASE("sync: an iPad opens its library before joining; types bind on join, what the main node puts in its tree draws there, and text waits for its font") {
    Machine main = main_node("n4-main");
    World& w = *main.world;
    dv::board::Library library(w);
    library.open();
    std::vector<std::byte> font = read_asset("fonts/InterVariable.ttf");
    font.resize(font.size() + 4);
    const dv::Hash128 f = dv::text::add_font(w, font.data(), font.size());
    Machine x = joining("n4-x", dv::MachineKind::IPad, main);
    dv::board::Library x_library(*x.world);
    x_library.open();
    std::vector<std::string> errors;
    x.world->on_error = [&](const std::string& m) { errors.push_back(m); };
    Forest forest{main, {&x}};
    const Id xe = join(forest, x);

    const Id parent = w.create(xe);
    dv::Placement pp;
    pp.pos = {10, 0, 0};
    w.set(parent, pp);
    const Id stroke = ink::create(w, pen(30), ink::Brush{}, ink::Pen{}, dv::Placement{}, parent);
    REQUIRE(forest.until([&] { return x.world->alive(stroke) && x.world->get<dv::WorldPlacement>(stroke); }));
    CHECK(x.world->get<dv::WorldPlacement>(stroke)->pos.x == 10);
    REQUIRE(forest.until([&] { return ink::outline(*x.world, stroke).size() == w.get<ink::Stroke>(stroke)->noutline; }));

    const Id t = dv::text::create(*x.world, "Hi", f, dv::text::Style{20}, dv::Placement{}, xe);
    CHECK(dv::text::glyph_runs(*x.world, t).glyphs.empty());
    REQUIRE(forest.until([&] { return dv::text::glyph_runs(*x.world, t).glyphs.size() == 2; }));
    REQUIRE(forest.until([&] { return w.alive(t) && dv::text::glyph_runs(w, t).glyphs.size() == 2; }));
    CHECK(errors.empty());
}

TEST_CASE("sync: an iPad reads video positions from the board step the main node sent, not from its own step count") {
    Machine main = main_node("n4-main");
    World& w = *main.world;
    dv::board::Library library(w);
    library.open();
    Machine x = joining("n4-x", dv::MachineKind::IPad, main);
    dv::board::Library x_library(*x.world);
    x_library.open();
    Forest forest{main, {&x}};
    const Id xe = join(forest, x);
    const char clip[] = "x";
    const Id v = dv::video::create(w, clip, sizeof(clip), dv::Placement{}, xe);
    dv::video::play(w, v, true);
    forest.run(30);
    REQUIRE(x.world->get<dv::video::Video>(v));
    // The main node stops; the iPad applies its last step, then steps on alone.
    REQUIRE(wait_until(
        [&] {
            x.world->step();
            return x.world->board_step() + 1 == w.step_number();
        },
        kJoinMs));
    const double here = dv::video::position(*x.world, v);
    CHECK(here == doctest::Approx(dv::video::position(w, v) - 1.0 / 60));
    for (int i = 0; i < 100; ++i) x.world->step();
    CHECK(dv::video::position(*x.world, v) == doctest::Approx(here));
}

std::vector<uint8_t> hid_with_input_and_output() {
    dv::hid::Builder b;
    b.usage_page(dv::hid::kGenericDesktop).usage(dv::hid::kGamePad).collection(dv::hid::kApplication);
    b.usage_page(dv::hid::kButtonPage).usage(1).logical_min(0).logical_max(1);
    b.report_size(1).report_count(1).input(dv::hid::kVariable);
    b.usage_page(dv::hid::kGenericDesktop).usage(dv::hid::kX).logical_min(-127).logical_max(127);
    b.report_size(8).report_count(1).output(dv::hid::kVariable);
    b.end_collection();
    return b.bytes();
}

TEST_CASE("sync: device components the main node puts in an iPad's tree reach it: screen, view, input binding and a HID description with its descriptor") {
    Machine main = main_node("n4-main");
    World& w = *main.world;
    dv::input::register_device_types(w);
    Machine x = joining("n4-x", dv::MachineKind::IPad, main);
    Forest forest{main, {&x}};
    const Id xe = join(forest, x);
    World& xw = *x.world;

    const Id view = w.create(xe);
    const Id fullscreen = w.create(xe);
    dv::ViewState view_state;
    view_state.camera = {12.5, -4.25, 0};
    view_state.zoom = 1.75f;
    view_state.fullscreen = fullscreen;
    w.set(view, view_state);
    const Id screen = w.create(xe);
    w.add<dv::OutputPort>(screen);
    dv::Screen screen_data;
    screen_data.size = {2048, 1536};
    screen_data.scale = 2;
    screen_data.refresh_hz = 120;
    screen_data.colour = dv::render::kSrgb;
    w.set(screen, screen_data);
    w.set(screen, dv::ScreenView{view});
    const Id controller = w.create(w.create(xe));
    w.add<dv::InputSource>(controller);
    w.add<dv::OutputPort>(controller);
    const std::vector<uint8_t> descriptor = hid_with_input_and_output();
    dv::input::HidDescription hid;
    hid.descriptor = w.payloads().put(descriptor.data(), descriptor.size(), w.step_number());
    hid.version = 3;
    hid.vendor = 0x1209;
    hid.product = 0x0001;
    std::memcpy(hid.name, "DaVinci pad", sizeof("DaVinci pad"));
    w.set(controller, hid);
    w.set(controller, dv::InputCategory{dv::input::Source::Gamepad});
    w.set(controller, dv::InputBinding{view, dv::InputBindingTarget::Element});

    REQUIRE(forest.until([&] { return xw.alive(controller) && xw.get<dv::input::HidDescription>(controller) && xw.get<dv::InputBinding>(controller); }));
    const dv::ScreenView* link = xw.get<dv::ScreenView>(screen);
    REQUIRE(link);
    CHECK(link->view == view);
    const dv::ViewState* got_view = xw.get<dv::ViewState>(view);
    REQUIRE(got_view);
    CHECK(got_view->fullscreen == fullscreen);
    CHECK(got_view->zoom == doctest::Approx(1.75));
    const dv::Screen* got_screen = xw.get<dv::Screen>(screen);
    REQUIRE(got_screen);
    CHECK(got_screen->size.x == 2048);
    CHECK(got_screen->refresh_hz == 120);
    CHECK(got_screen->colour.red.x == doctest::Approx(dv::render::kSrgb.red.x));
    CHECK(xw.has<dv::OutputPort>(screen));
    CHECK(xw.has<dv::InputSource>(controller));
    CHECK(xw.get<dv::InputCategory>(controller)->category == dv::input::Source::Gamepad);
    CHECK(xw.get<dv::InputBinding>(controller)->target == dv::InputBindingTarget::Element);
    CHECK(xw.get<dv::InputBinding>(controller)->element == view);
    const dv::input::HidDescription* got = xw.get<dv::input::HidDescription>(controller);
    CHECK((got->version == 3 && got->vendor == 0x1209 && got->product == 0x0001));
    CHECK(std::strcmp(got->name, "DaVinci pad") == 0);
    const dv::PayloadBytes* bytes = nullptr;
    REQUIRE(forest.until([&] { return (bytes = xw.payloads().fetch(got->descriptor, xw.step_number())) != nullptr; }));
    REQUIRE(bytes->size() == descriptor.size());
    CHECK(std::memcmp(bytes->data(), descriptor.data(), descriptor.size()) == 0);
    std::vector<dv::hid::Field> fields;
    REQUIRE(dv::hid::read(std::span(reinterpret_cast<const uint8_t*>(bytes->data()), bytes->size()), fields));
    CHECK(std::any_of(fields.begin(), fields.end(), [](const dv::hid::Field& f) { return f.kind == dv::hid::Field::Kind::Output; }));
}

TEST_CASE("sync: why an iPad can't draw an entity in its tree reaches the main node") {
    Board b;
    const Id drawing = b.w().create(b.xe);
    const dv::Hash128 description = b.w().payloads().put("a description", 13, b.w().step_number());
    b.w().set(drawing, dv::RenderDescription{description});
    REQUIRE(b.forest.until([&] { return b.xw().alive(drawing) && b.xw().has<dv::RenderDescription>(drawing); }));
    b.xw().set(drawing, dv::RenderFailure{description.lo, "not a render description"});
    REQUIRE(b.forest.until([&] { return b.w().has<dv::RenderFailure>(drawing); }));
    CHECK(b.w().get<dv::RenderFailure>(drawing)->description == description.lo);
    CHECK(std::string(b.w().get<dv::RenderFailure>(drawing)->why) == "not a render description");
}

TEST_CASE("sync: an iPad follows its tree through a peak, a clear and growing again, and gives the memory back between") {
    Machine main = main_node("n4-main");
    World& w = *main.world;
    Machine x = joining("n4-x", dv::MachineKind::IPad, main);
    Forest forest{main, {&x}};
    const Id xe = join(forest, x);
    dv::Store& ipad = x.world->store();
    std::vector<Id> ids;
    // As ink leaves them, one id in 16 stays: the peak's ids spread over 1,094 runs.
    constexpr uint32_t kStayPerRun = dv::kRunSlots / 16;
    auto grow = [&](float tag) {
        for (int i = 0; i < 70000; ++i) {
            const uint64_t next = w.store().next_counter(dv::kNodeDevice);
            if (i % kStayPerRun == 0) w.store().set_next_counter(dv::kNodeDevice, (next | dv::kRunMask) + 1);
            const Id e = w.create(xe);
            w.set(e, dv::Placement{{double(tag), double(i), 0}});
            ids.push_back(e);
        }
    };
    const size_t base = ipad.live_entities();
    grow(1);
    REQUIRE(forest.until([&] { return ipad.live_entities() == base + ids.size(); }, 4 * kJoinMs));
    // The entities from before the peak are in the first group of places; the peak filled a second and began a third.
    REQUIRE(ipad.pages.units.n == 3);
    for (Id e : ids) w.destroy(e);
    ids.clear();
    REQUIRE(forest.until([&] { return ipad.live_entities() == base; }, 4 * kJoinMs));
    forest.run(int(dv::Store::kIdleSteps + (size_t(32) << 20) / dv::Store::kGiveBackBytes + 8));
    for (size_t group = 0; group < 3; ++group) CHECK(bool(ipad.pages.units[group].given_back) == (group > 0));
    grow(2);
    REQUIRE(forest.until([&] { return ipad.live_entities() == base + ids.size(); }, 4 * kJoinMs));
    for (size_t i = 0; i < ids.size(); ++i) {
        const dv::Placement* p = x.world->get<dv::Placement>(ids[i]);
        REQUIRE(p);
        REQUIRE(p->pos.x == 2);
        REQUIRE(p->pos.y == double(i));
    }
}

dv::Placement at_x(double x) {
    dv::Placement p;
    p.pos = {x, 0, 0};
    return p;
}

double x_of(World& w, Id id) {
    const dv::Placement* p = w.alive(id) ? w.get<dv::Placement>(id) : nullptr;
    return p ? p->pos.x : -1;
}

TEST_CASE("sync: the main node starts again from its save; the iPad joins its new run, keeps what it did meanwhile, and the main node gets it") {
    ScratchDir dir;
    const Tune short_idle = [](QuicConfig& config) { config.idle_timeout_ms = std::uint32_t(2000 * kSlowdown); };
    std::string address;
    Machine x;
    Id xe, ball, mine;
    {
        Machine main = main_node("n4-main");
        World& w = *main.world;
        dv::save::Saver saver(w, dir.path, 9);
        address = address_of(*main.stack);
        Start x_start;
        x_start.tune = short_idle;
        x = joining("n4-x", dv::MachineKind::IPad, main, std::move(x_start));
        Forest forest{main, {&x}};
        xe = join(forest, x);
        ball = w.create(xe);
        w.set(ball, at_x(3));
        mine = x.world->create(xe);
        x.world->set(mine, at_x(4));
        REQUIRE(forest.until([&] { return x_of(*x.world, ball) == 3 && x_of(w, mine) == 4; }));
        forest.run(10);
        saver.flush();
        forest.run(10);
    }
    // The main node is gone; the iPad works on.
    x.world->set(mine, at_x(9));
    for (int i = 0; i < 10; ++i) {
        x.world->step();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    dv::save::Loaded loaded = dv::save::load(dir.path);
    REQUIRE(loaded.world);
    Start again;
    again.listen = address;
    again.world = std::move(loaded.world);
    Machine main = main_node("n4-main", std::move(again));
    Forest forest{main, {&x}};
    REQUIRE(forest.until([&] { return main.sync->joined(xe) && x.sync->joined() && x.sync->run() == main.sync->run() && x_of(*main.world, mine) == 9; },
                         4 * kJoinMs));
    CHECK(x_of(*x.world, ball) == 3);
    CHECK(x_of(*x.world, mine) == 9);
}

#if defined(__linux__)
std::set<int> fds_in(const std::string& dir) {
    std::set<int> out;
    DIR* d = opendir(dir.c_str());
    if (!d) return out;
    const int own = dirfd(d);
    while (dirent* e = readdir(d))
        if (e->d_name[0] != '.' && std::atoi(e->d_name) != own) out.insert(std::atoi(e->d_name));
    closedir(d);
    return out;
}

std::string target_of(const std::string& link) {
    char target[512] = {};
    const ssize_t n = readlink(link.c_str(), target, sizeof(target) - 1);
    return n > 0 ? std::string(target, size_t(n)) : "?";
}

// The descriptors a program exec'd from here holds and what each names, read once it echoes a byte, so its exec has finished closing.
std::map<int, std::string> inherited() {
    int in[2], out[2];
    REQUIRE(::pipe2(in, O_CLOEXEC) == 0);
    REQUIRE(::pipe2(out, O_CLOEXEC) == 0);
    const pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        execl("/bin/cat", "cat", nullptr);
        _exit(127);
    }
    ::close(in[0]);
    ::close(out[1]);
    char ping = 'x', echoed = 0;
    REQUIRE(::write(in[1], &ping, 1) == 1);
    REQUIRE(::read(out[0], &echoed, 1) == 1);
    const std::string dir = "/proc/" + std::to_string(pid) + "/fd";
    std::map<int, std::string> fds;
    for (int fd : fds_in(dir)) fds[fd] = target_of(dir + "/" + std::to_string(fd));
    ::close(in[1]);
    ::close(out[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    return fds;
}

TEST_CASE("sync: what the main node and an iPad open closes on exec: their stacks' sockets and wake descriptors, saves and the session file") {
    const std::set<int> before = fds_in("/proc/self/fd");
    ScratchDir dir;
    Machine main = main_node("n4-main");
    dv::save::Saver saver(*main.world, dir.path + "/n", 1);
    Start x_start;
    x_start.sync.session_file = dir.path + "/x.session";
    Machine x = joining("n4-x", dv::MachineKind::IPad, main, std::move(x_start));
    Forest forest{main, {&x}};
    join(forest, x);
    std::set<int> opened;
    for (int fd : fds_in("/proc/self/fd"))
        if (!before.count(fd)) opened.insert(fd);
    REQUIRE(opened.size() >= 4);
    for (int fd : opened)
        CHECK_MESSAGE((fcntl(fd, F_GETFD) & FD_CLOEXEC), "descriptor " << fd << " (" << target_of("/proc/self/fd/" + std::to_string(fd)) << ") stays open across exec");
    saver.flush();
    x.sync->flush_storage();
    std::map<int, std::string> child = inherited();
    for (int fd : opened) CHECK_MESSAGE(!child.count(fd), "an exec'd program holds descriptor " << fd << " (" << child[fd] << ")");
}
#endif

} // namespace
} // namespace quic_test
