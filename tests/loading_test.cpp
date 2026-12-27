#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "agent/red_png.hpp"
#include "assets.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/ink_interact.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/text.hpp"
#include "davinci/render/renderer.hpp"
#include "davinci/save.hpp"
#include "davinci/step_reads.hpp"
#include "scratch_dir.hpp"
#include "slow_files.hpp"
#include "stb_image_write.h"
#include "test_world.hpp"

// Files, pictures and models are loaded beside the steps, by dv.load.

using namespace dv;
using std::chrono::milliseconds;

namespace loading_test {
// Pictures no entity shows yet.
struct Album {
    Hash128 second, third;
};
} // namespace loading_test
DV_FIELDS(loading_test::Album, second, third)

namespace {

using loading_test::Album;

constexpr milliseconds kSlowRead{200};
// A step that waited for one slow read would take twice as long.
constexpr double kLongStep = 100;
constexpr auto kPatience = std::chrono::seconds(60);

std::vector<ink::Sample> line(int samples, float y) {
    std::vector<ink::Sample> out;
    for (int i = 0; i < samples; ++i) out.push_back({float(i) * 3, y, 0.5f, float(i) * 4});
    return out;
}

// A board that was saved, and opens again from files that take long to read.
struct Reopened {
    ScratchDir dir;
    std::unique_ptr<SlowFiles> files;
    std::unique_ptr<World> w;
    std::unique_ptr<board::Library> lib;
    Longest opening, steps;

    explicit Reopened(const std::function<void(World&, Id root)>& fill, milliseconds each = kSlowRead) {
        {
            const auto first = test_world(0, size_t(1) << 30);
            board::Library library(*first);
            const Id root = library.open();
            save::Saver saver(*first, dir.path, 1);
            fill(*first, root);
            for (int i = 0; i < 5; ++i) first->step();
            saver.flush();
        }
        save::Loaded loaded = save::load(dir.path, size_t(1) << 30);
        REQUIRE_MESSAGE(loaded.world, loaded.error);
        w = std::move(loaded.world);
        files = std::make_unique<SlowFiles>(save::payload_reader(dir.path), each);
        w->payloads().backing = files->reader();
        lib = std::make_unique<board::Library>(*w);
        opening.of([&] { lib->open(); });
    }
    double step() {
        const double took = steps.of([&] { w->step(); });
        std::this_thread::sleep_for(milliseconds(1));
        return took;
    }
    template <class F> bool until(F&& done) {
        const auto end = std::chrono::steady_clock::now() + kPatience;
        while (!done()) {
            if (std::chrono::steady_clock::now() > end) return false;
            step();
        }
        return true;
    }
    bool shown(Id id) {
        const Bounds* b = w->get<Bounds>(id);
        return b && b->min.x <= b->max.x;
    }
    void check_no_step_waited() {
        CHECK(opening.ms < kLongStep);
        CHECK(steps.ms < kLongStep);
        CHECK(files->by_the_steps == 0);
    }
};

// A PNG of its own for each number, 4 by 3.
std::vector<unsigned char> picture(int number) {
    std::vector<unsigned char> out(std::begin(kRedPng), std::end(kRedPng));
    for (int shift = 0; shift < 32; shift += 8) out.push_back(uint8_t(number >> shift));
    return out;
}

std::vector<unsigned char> picture_of_width(int width) {
    const std::vector<unsigned char> pixels(size_t(width) * 4, 200);
    std::vector<unsigned char> out;
    stbi_write_png_to_func(
        [](void* to, void* data, int n) {
            const auto* from = static_cast<const unsigned char*>(data);
            static_cast<std::vector<unsigned char>*>(to)->insert(static_cast<std::vector<unsigned char>*>(to)->end(), from, from + n);
        },
        &out, width, 1, 4, pixels.data(), width * 4);
    return out;
}

// Keeps the size of every picture it was given, and draws nothing.
struct PictureDevice : render::Device {
    using Handle = render::DeviceHandle;
    Handle next = 1;
    std::map<Handle, uint32_t> widths;
    std::vector<uint32_t> written;

    uint32_t features() const override { return render::kAllFeatures; }
    render::Limits limits() const override {
        render::Limits out;
        out.texture_size = 16384;
        out.buffer_bytes = out.uniform_range = out.storage_range = uint64_t(1) << 30;
        out.dispatch[0] = out.dispatch[1] = out.dispatch[2] = 65535;
        return out;
    }
    render::Code code() const override { return render::Code::Spirv; }
    bool clip_y_down() const override { return true; }
    uint64_t binding_alignment() const override { return 16; }
    Handle create_buffer(const render::BufferInfo&) override { return next++; }
    Handle create_texture(const render::TextureInfo& info) override {
        widths[next] = info.width;
        return next++;
    }
    Handle create_sampler(const render::SamplerInfo&) override { return next++; }
    Handle create_pipeline(const render::PipelineInfo&, std::string*) override { return next++; }
    void destroy(Handle) override {}
    void write_buffer(Handle, uint64_t, std::span<const std::byte>) override {}
    void zero_buffer(Handle) override {}
    void write_texture(Handle texture, std::span<const std::byte>) override { written.push_back(widths[texture]); }
    void begin_render_pass(const render::RenderPassInfo&) override {}
    void end_render_pass() override {}
    void execute(const render::Call&) override {}
    bool submit(std::string*) override { return true; }
    bool read_texture(Handle, std::vector<std::byte>&) override { return false; }
    bool read_buffer(Handle, uint64_t, uint64_t, std::vector<std::byte>&) override { return false; }
};

// The board on a screen, whose scene binds each image's picture.
struct Screened {
    PictureDevice device;
    render::Renderer renderer;
    render::DeviceHandle target = device.create_texture({64, 64, render::kWorkingFormat, render::kUseAttachment});
    Longest drawing;

    explicit Screened(Reopened& b) : renderer(*b.w, device, b.lib->order()) {
        render::Resource shows;
        shows.name = "picture";
        shows.kind = render::Kind::Texture;
        shows.origin = render::Origin::World;
        shows.world.source = render::Source::Payload;
        shows.world.type = Reflect<image::Image>::name;
        shows.world.field = "encoded";
        shows.world.view = render::kImageView;
        render::Description scene;
        scene.scope = render::Scope::Instances;
        scene.query = renderer.scene().kinds();
        scene.resources = {shows};
        REQUIRE(render::validate(scene) == "");
        renderer.set_scene(render::put(*b.w, scene));
    }
    render::RenderResult draw() {
        render::RenderResult out;
        drawing.of([&] { out = renderer.render({{0, 0, 0}, 1, {64, 64}, 1}, target, 64, 64); });
        return out;
    }
    size_t pictures(uint32_t width) const { return size_t(std::count(device.written.begin(), device.written.end(), width)); }
};

// A screen of 800 by 600 at a point of the board.
void look_at(World& w, Vec3d at) {
    const Id view = w.create(Id{}), screen = w.create(Id{});
    w.set(view, ViewState{at, 1, {}});
    Screen shown;
    shown.size = {800, 600};
    w.set(screen, shown);
    w.set(screen, ScreenView{view});
}

} // namespace

TEST_CASE("loading: no step of a board that opens again waits for a file, and its text, its ink and a stroke left half drawn are all there soon after") {
    Id words, stroke, half;
    Reopened b([&](World& w, Id root) {
        const std::vector<std::byte> font = read_asset("fonts/InterVariable.ttf");
        words = text::create(w, "Hello", text::add_font(w, font.data(), font.size()), text::Style{}, Placement{}, root);
        stroke = ink::create(w, line(200, 50), ink::Brush{}, {}, Placement{}, root);
        half = ink::begin(w, ink::Brush{}, {}, Placement{}, root);
        ink::add(w, half, line(100, 90));
    });
    const auto all_there = [&] {
        return b.shown(words) && b.shown(stroke) && b.shown(half) && b.w->get<ink::Stroke>(half)->complete && text::glyph_runs(*b.w, words).glyphs.size() == 5;
    };
    CHECK(b.until(all_there));
    MESSAGE("opened in " << b.opening.ms << " ms, longest step " << b.steps.ms << " ms, " << b.files->read().size() << " reads of " << kSlowRead.count() << " ms");
    b.check_no_step_waited();
}

TEST_CASE("loading: a board of 5,000 pictures opens at once and fills up while its steps go on") {
    constexpr int kPictures = 5000;
    Reopened b(
        [&](World& w, Id root) {
            for (int i = 0; i < kPictures; ++i) {
                const std::vector<unsigned char> png = picture(i);
                Placement at;
                at.pos = {double(i % 100) * 10, double(i / 100) * 10, 0};
                REQUIRE(image::create(w, png.data(), png.size(), at, root));
            }
        },
        milliseconds(1));
    Screened screen(b);
    const auto began = std::chrono::steady_clock::now();
    const double first_step = b.step();
    screen.draw();
    const double first_drawn = screen.drawing.ms;
    const bool all = b.until([&] {
        screen.draw();
        return screen.pictures(4) == kPictures;
    });
    const double until_all = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();
    MESSAGE("opened in " << b.opening.ms << " ms, first step " << first_step << " ms, first drawn in " << first_drawn << " ms, longest step " << b.steps.ms
                         << " ms, longest drawing " << screen.drawing.ms << " ms, of its own work " << screen.drawing.ran_ms << " ms, all " << screen.pictures(4) << " pictures after " << until_all << " s");
    CHECK(all);
    CHECK(first_drawn < kLongStep);
    CHECK(screen.drawing.ran_ms < kLongStep);
    b.check_no_step_waited();
}

TEST_CASE("loading: what is nearest to a view comes first") {
    constexpr int kPictures = 400, kApart = 100, kFirst = 40;
    std::vector<Id> row;
    Reopened b(
        [&](World& w, Id root) {
            for (int i = 0; i < kPictures; ++i) {
                const std::vector<unsigned char> png = picture(i);
                Placement at;
                at.pos = {double(i) * kApart, 0, 0};
                row.push_back(image::create(w, png.data(), png.size(), at, root));
            }
        },
        milliseconds(1));
    look_at(*b.w, {double(kPictures * kApart), 0, 0});
    b.step();
    std::unordered_map<Hash128, int, Hash128Hash> place;
    for (int i = 0; i < kPictures; ++i) {
        const Payloads::For look(b.w->payloads(), row[size_t(i)]);
        const Hash128 h = b.w->get<image::Image>(row[size_t(i)])->encoded;
        place[h] = i;
        b.w->payloads().fetch(h, b.w->step_number());
    }
    CHECK(b.until([&] { return nothing_loads(*b.w); }));
    const std::vector<Hash128> read = b.files->read();
    REQUIRE(read.size() == kPictures);
    int farthest = kPictures;
    for (int i = 0; i < kFirst; ++i) farthest = std::min(farthest, place.at(read[size_t(i)]));
    CHECK(farthest >= kPictures - 2 * kFirst);
}

TEST_CASE("loading: what comes for an entity that is gone by then is dropped") {
    Id shown;
    Reopened b([&](World& w, Id root) { shown = image::create(w, kRedPng, sizeof(kRedPng), Placement{}, root); }, milliseconds(50));
    Payloads& payloads = b.w->payloads();
    const Hash128 h = b.w->get<image::Image>(shown)->encoded;
    {
        const Payloads::For look(payloads, shown);
        payloads.fetch(h, b.w->step_number());
    }
    b.step();
    b.w->destroy(shown);
    CHECK(b.until([&] { return nothing_loads(*b.w); }));
    b.step();
    CHECK(b.files->read().size() == 1);
    CHECK_FALSE(payloads.has(h));
}

TEST_CASE("loading: an image that changes twice while its pictures load keeps the old one until the newest is there, and never shows the one between") {
    Id shown;
    Reopened b([&](World& w, Id root) {
        const auto first = picture_of_width(5), second = picture_of_width(6), third = picture_of_width(7);
        shown = image::create(w, first.data(), first.size(), Placement{}, root);
        const auto keep = [&](const std::vector<unsigned char>& png) { return w.payloads().put(png.data(), png.size(), w.step_number()); };
        w.set(w.create(root), Album{keep(second), keep(third)});
    });
    Album album;
    b.w->query<const Album>().each([&](Id, const Album& a) { album = a; });
    Screened screen(b);
    REQUIRE(b.until([&] {
        screen.draw();
        return screen.pictures(5) == 1;
    }));

    for (const auto& [encoded, width] : {std::pair(album.second, 6u), std::pair(album.third, 7u)}) {
        b.w->set(shown, image::Image{encoded, width, 1, 4, 0});
        b.step();
        const render::RenderResult drawn = screen.draw();
        CHECK(drawn.scene_items == 1);
        CHECK(drawn.refused.empty());
    }
    CHECK(screen.pictures(7) == 0);
    size_t missing = 0;
    CHECK(b.until([&] {
        const render::RenderResult drawn = screen.draw();
        missing += drawn.scene_items != 1 || !drawn.refused.empty();
        return screen.pictures(7) == 1;
    }));
    CHECK(missing == 0);
    CHECK(screen.pictures(6) == 0);
    b.check_no_step_waited();
}

TEST_CASE("loading: cuts of a stroke whose samples are not here yet wait for them and are made in order") {
    Id stroke;
    Reopened b([&](World& w, Id root) { stroke = ink::create(w, line(200, 0), ink::Brush{}, {}, Placement{}, root); });
    const Id view = b.w->create(Id{});
    b.w->set(view, ViewState{});
    input::Router router(*b.w, b.lib->picking(), view);
    input::LocalHolds holds(*b.w);
    ink_input::install(router, holds);
    std::vector<std::string> said;
    b.w->on_error = [&](const std::string& what) { said.push_back(what); };
    const auto strokes = [&] {
        size_t n = 0;
        b.w->query<const ink::Stroke>().each([&](Id, const ink::Stroke&) { ++n; });
        return n;
    };
    // The stroke keeps the piece before a cut, so in the other order the cut at 300 would miss it.
    b.w->send(stroke, ink_input::Cut{0, view, {300, -20}, {300, 20}, 5});
    b.w->send(stroke, ink_input::Cut{0, view, {100, -20}, {100, 20}, 5});
    b.step();
    CHECK(b.until([&] { return strokes() == 3; }));
    CHECK(said.empty());
    b.check_no_step_waited();
}

TEST_CASE("loading: dv.load is in the list of systems as an asynchronous one, with its last pull and push") {
    Id shown;
    Reopened b([&](World& w, Id root) { shown = image::create(w, kRedPng, sizeof(kRedPng), Placement{}, root); }, milliseconds(20));
    const auto listed = [&] {
        const std::vector<World::SystemInfo> all = b.w->systems();
        const auto at = std::find_if(all.begin(), all.end(), [](const auto& s) { return s.name == "dv.load"; });
        return at == all.end() ? World::SystemInfo{} : *at;
    };
    b.step();
    CHECK(listed().asynchronous);
    b.w->payloads().fetch(b.w->get<image::Image>(shown)->encoded, b.w->step_number());
    const uint64_t asked = b.w->step_number();
    CHECK(b.until([&] { return nothing_loads(*b.w); }));
    CHECK(listed().last_pull == asked);
    CHECK(listed().last_push > asked);
}

TEST_CASE("loading: the tests' own check hears a step that reads a file, and only a step") {
    static int heard;
    heard = 0;
    const auto kept = std::exchange(on_step_read, [](const char*) { ++heard; });
    {
        ScratchDir dir;
        const std::string words = "on disk";
        const Hash128 h = content_hash(words.data(), words.size());
        {
            const auto first = test_world(0);
            save::Saver saver(*first, dir.path, 1);
            first->set(first->create(Id{}), Album{h, {}});
            first->payloads().put(words.data(), words.size(), first->step_number());
            first->step();
            saver.flush();
        }
        const auto w = test_world(0);
        const auto files = save::payload_reader(dir.path);
        std::vector<std::byte> out;
        w->system("reads", [&](World&) { CHECK(files(h, out)); });
        CHECK(files(h, out));
        CHECK(heard == 0);
        w->step();
        CHECK(heard > 0);
    }
    on_step_read = kept;
}
