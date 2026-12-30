#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <span>
#include <string>
#include <thread>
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
#include "davinci/lib/tree_sync.hpp"
#include "davinci/render/colour.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "davinci/render/model_look.hpp"
#include "davinci/render/renderer.hpp"
#include "davinci/save.hpp"
#include "davinci/step_reads.hpp"
#include "draws_from.hpp"
#include "gltf.hpp"
#include "scratch_dir.hpp"
#include "slow_files.hpp"
#include "stb_image_write.h"
#include "test_world.hpp"

// Files, pictures and models are loaded beside the steps, by dv.load.

using namespace dv;
using std::chrono::milliseconds;

namespace loading_test {
// Payloads that no entity shows yet.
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

// What dv.payloads takes in at once.
constexpr int kTakenAtOnce = 500;

bool all_read(SlowFiles& files, size_t count) {
    const auto end = std::chrono::steady_clock::now() + kPatience;
    while (files.read().size() < count && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(milliseconds(1));
    return files.read().size() >= count;
}

// A world that asked for 2,000 payloads, all of them read from its files and none taken in yet.
struct AllRead {
    static constexpr int kFiles = 4 * kTakenAtOnce;
    std::unordered_map<Hash128, std::vector<std::byte>, Hash128Hash> kept;
    std::vector<Hash128> asked;
    SlowFiles files{[this](Hash128 h, std::vector<std::byte>& out) {
                        const auto found = kept.find(h);
                        if (found != kept.end()) out = found->second;
                        return found != kept.end();
                    },
                    milliseconds(0)};
    std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    Payloads& p = w->payloads();
    board::Library library{*w};

    AllRead() {
        for (int i = 0; i < kFiles; ++i) {
            std::vector<std::byte> file(100, std::byte{7});
            std::memcpy(file.data(), &i, sizeof(i));
            asked.push_back(content_hash(file.data(), file.size()));
            kept.emplace(asked.back(), std::move(file));
        }
        library.open();
        p.backing = files.reader();
        // dv.load runs from the first step on.
        w->step();
        for (const Hash128 h : asked) p.held(h, w->step_number());
        p.loader->hand_over();
        REQUIRE(all_read(files, asked.size()));
        REQUIRE(there() == 0);
    }
    int there() const {
        return int(std::count_if(asked.begin(), asked.end(), [&](Hash128 h) { return p.has(h); }));
    }
};

// A PNG of its own for each number, 4 by 3.
std::vector<unsigned char> picture(int number) {
    std::vector<unsigned char> out(std::begin(kRedPng), std::end(kRedPng));
    for (int shift = 0; shift < 32; shift += 8) out.push_back(uint8_t(number >> shift));
    return out;
}

std::vector<unsigned char> picture_of_width(int width, int height = 1) {
    const std::vector<unsigned char> pixels(size_t(width) * size_t(height) * 4, 200);
    std::vector<unsigned char> out;
    stbi_write_png_to_func(
        [](void* to, void* data, int n) {
            const auto* from = static_cast<const unsigned char*>(data);
            static_cast<std::vector<unsigned char>*>(to)->insert(static_cast<std::vector<unsigned char>*>(to)->end(), from, from + n);
        },
        &out, width, height, 4, pixels.data(), width * 4);
    return out;
}

// Keeps the size of every picture it was given, can take long to compile and to take in pixels, and draws nothing.
struct PictureDevice : render::Device {
    const render::Code runs;
    using Handle = render::DeviceHandle;
    Handle next = 1;
    std::map<Handle, uint32_t> widths;
    std::vector<uint32_t> written;
    size_t bytes_written = 0;
    // How many bytes each texture and buffer has room for, and was given.
    struct Filled {
        uint64_t room = 0, given = 0;
        bool whole() const { return given >= room; }
    };
    std::map<Handle, Filled> filled;
    // The first four bytes each buffer was given.
    std::map<Handle, uint32_t> number;
    // So many textures it has no memory for.
    int no_memory_for = 0;
    // What the draws since this was cleared have bound, by the name it has there: the last one, and each.
    std::map<std::string, Handle> drawn_from;
    std::map<std::string, std::set<Handle>> all_drawn_from;
    milliseconds compiling{0}, each_megabyte{0};
    std::atomic<int> compiled{0};

    explicit PictureDevice(render::Code code = render::Code::Spirv) : runs(code) {}

    uint32_t features() const override { return render::kAllFeatures; }
    render::Limits limits() const override {
        render::Limits out;
        out.texture_size = 16384;
        out.buffer_bytes = out.uniform_range = out.storage_range = uint64_t(1) << 30;
        out.dispatch[0] = out.dispatch[1] = out.dispatch[2] = 65535;
        return out;
    }
    render::Code code() const override { return runs; }
    bool clip_y_down() const override { return true; }
    uint64_t binding_alignment() const override { return 16; }
    Handle create_buffer(const render::BufferInfo& info) override {
        filled[next] = {info.bytes, 0};
        return next++;
    }
    Handle create_texture(const render::TextureInfo& info) override {
        if (no_memory_for && no_memory_for--) return render::kNoHandle;
        widths[next] = info.width;
        filled[next] = {uint64_t(info.width) * info.height * render::bytes_per_pixel(info.format), 0};
        return next++;
    }
    Handle create_sampler(const render::SamplerInfo&) override { return next++; }
    std::function<Handle()> compile_pipeline(const render::PipelineInfo& info, std::string*) override {
        std::this_thread::sleep_for(compiling);
        compiled += info.stages.size() == 2;
        return [this] { return next++; };
    }
    void destroy(Handle h) override { filled.erase(h); }
    void write_buffer(Handle h, uint64_t offset, std::span<const std::byte> bytes) override {
        filled.at(h).given += bytes.size();
        std::this_thread::sleep_for(each_megabyte * (bytes.size() >> 20));
        if (offset == 0 && bytes.size() >= sizeof(uint32_t)) std::memcpy(&number[h], bytes.data(), sizeof(uint32_t));
    }
    void zero_buffer(Handle) override {}
    void copy_buffer(Handle, Handle, uint64_t, uint64_t) override {}
    void write_rows(Handle texture, uint32_t first, std::span<const std::byte> pixels) override {
        if (first == 0) written.push_back(widths[texture]);
        bytes_written += pixels.size();
        filled.at(texture).given += pixels.size();
        std::this_thread::sleep_for(each_megabyte * double(pixels.size()) / double(1 << 20));
    }
    void begin_render_pass(const render::RenderPassInfo&) override {}
    void end_render_pass() override {}
    void execute(const render::Call& call) override {
        for (const render::Binding& b : call.bindings) {
            drawn_from[b.param->name] = b.resource;
            all_drawn_from[b.param->name].insert(b.resource);
        }
    }
    bool submit(std::string*) override { return true; }
    bool read_texture(Handle, std::vector<std::byte>&) override { return false; }
    bool read_buffer(Handle, uint64_t, uint64_t, std::vector<std::byte>&) override { return false; }
};

render::Resource picture_from(const char* name, const char* type, const char* field) {
    return from_world(name, render::Kind::Texture, {render::Source::Payload, type, field, render::kImageView});
}

// A screen that shows all of these tests' boards at once.
constexpr Vec2 kWholeBoard{20000, 20000};

// The board on a screen, whose scene binds each image's picture.
struct Screened {
    PictureDevice device;
    render::Renderer renderer;
    render::DeviceHandle target = device.create_texture({64, 64, render::kWorkingFormat, render::kUseAttachment});
    Longest drawing;
    int frames = 0;
    render::ViewParams view{{0, 0, 0}, 1, {64, 64}, 1};

    explicit Screened(Reopened& b) : renderer(*b.w, device, b.lib->order()) { show(*b.w, {picture_from("picture", Reflect<image::Image>::name, "encoded")}); }
    void show(World& w, std::vector<render::Resource> resources) {
        render::Description scene;
        scene.scope = render::Scope::Instances;
        scene.query = renderer.scene().kinds();
        scene.resources = std::move(resources);
        REQUIRE(render::validate(scene) == "");
        renderer.set_scene(render::put(w, scene));
    }
    // With a scene that draws each image, the device sees which picture that is done with.
    void draw_images(World& w) {
        render::Description scene = draws_from(w, render::Scope::Instances, {picture_from("picture", Reflect<image::Image>::name, "encoded")});
        scene.query = renderer.scene().kinds();
        REQUIRE(render::validate(scene) == "");
        renderer.set_scene(render::put(w, scene));
    }
    // Counts the items of what has come: the area of what hasn't is none of them.
    render::RenderResult draw(const render::RenderOptions& options = {}) {
        render::RenderResult out;
        drawing.of([&] { out = renderer.render(view, target, 64, 64, options); });
        out.scene_items -= std::min(out.scene_items, areas());
        return out;
    }
    uint32_t areas() {
        const render::GpuScene& scene = renderer.scene();
        const float red = render::working_colour(render::kPlainLook).x;
        return uint32_t(std::count_if(scene.order().begin(), scene.order().end(), [&](uint32_t item) { return scene.items()[item].color.x == red; }));
    }
    // A frame of a display, which has only so much time.
    render::RenderResult frame() {
        render::RenderOptions options;
        options.shown_at = double(++frames) / 120;
        return draw(options);
    }
    // The picture that was drawn last.
    render::DeviceHandle drawn() const { return device.drawn_from.at("picture"); }
    uint32_t width() const { return device.widths.at(drawn()); }
    // The width of each picture that was sent; what has none is drawn with one pixel.
    std::vector<uint32_t> sent() const {
        std::vector<uint32_t> out = device.written;
        std::erase(out, 1u);
        return out;
    }
    size_t pictures(uint32_t width) const { return size_t(std::count(device.written.begin(), device.written.end(), width)); }
};

// Every picture's decode waits here while it is shut, and how often each is to halve its sides is kept in the order in which they begin.
class Gate {
public:
    explicit Gate(render::PayloadViews& views) {
        const auto plain = std::make_shared<render::PayloadViews>();
        const auto held = [state = state_, plain](std::span<const std::byte> payload, render::GpuData& out, std::string& error) {
            {
                const std::lock_guard<std::mutex> g(state->m);
                state->began.push_back(out.halvings);
            }
            const auto end = std::chrono::steady_clock::now() + kPatience;
            while (state->shut && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(milliseconds(1));
            return (*plain->find(render::kImageView))(payload, out, error);
        };
        views.add(render::kImageView, held, [plain](std::span<const std::byte> payload) { return plain->size(render::kImageView, payload); });
    }
    ~Gate() { shut(false); }
    Gate(const Gate&) = delete;
    Gate& operator=(const Gate&) = delete;
    void shut(bool on) { state_->shut = on; }
    std::vector<uint32_t> began() const {
        const std::lock_guard<std::mutex> g(state_->m);
        return state_->began;
    }

private:
    struct State {
        std::mutex m;
        std::vector<uint32_t> began;
        std::atomic<bool> shut{false};
    };
    std::shared_ptr<State> state_ = std::make_shared<State>();
};

// An entity whose own description draws from a payload, a kilobyte unless said, which begins with a number.
struct Chart {
    World& w;
    Id id;
    size_t bytes_each;

    Chart(World& world, Id root, size_t size = 1 << 10) : w(world), id(world.create(root)), bytes_each(size) {
        w.set(id, Placement{});
        change(0);
        const render::WorldBinding bytes{render::Source::Payload, Reflect<Album>::name, "second", render::kBytesView};
        const render::Description d = draws_from(w, render::Scope::Element, {from_world("bytes", render::Kind::Buffer, bytes)});
        REQUIRE(render::validate(d) == "");
        w.set(id, RenderDescription{render::put(w, d)});
    }
    void change(uint32_t number) {
        const std::vector<uint32_t> bytes(bytes_each / sizeof(uint32_t), number);
        w.set(id, Album{w.payloads().put(bytes.data(), bytes.size() * sizeof(uint32_t), w.step_number()), {}});
    }
    static uint32_t drawn(const PictureDevice& device) { return device.number.at(device.drawn_from.at("bytes")); }
};

// A description that draws a triangle with each of so many shaders.
Hash128 triangles(World& w, uint32_t shaders) {
    const auto code = [&](uint32_t which) {
        const std::vector<std::byte> bytes(16, std::byte(which));
        return w.payloads().put(bytes.data(), bytes.size(), w.step_number());
    };
    render::Description d;
    d.resources.resize(1);
    d.resources[0].name = "target";
    d.resources[0].kind = render::Kind::Texture;
    d.resources[0].origin = render::Origin::World;
    d.resources[0].world.source = render::Source::Target;
    d.passes.resize(1);
    d.passes[0].name = "draw";
    d.passes[0].color = {{0, render::Load::Keep, {}}};
    for (uint32_t i = 0; i < shaders; ++i) {
        render::Shader shader;
        shader.entries.resize(2);
        shader.entries[0].name = "vertex";
        shader.entries[1].name = "fragment";
        shader.entries[1].stage = render::Stage::Fragment;
        shader.spirv = code(3 * i);
        shader.entries[0].msl = code(3 * i + 1);
        shader.entries[1].msl = code(3 * i + 2);
        render::Pipeline with;
        with.shader = render::put(w, shader);
        with.vertex = "vertex";
        with.fragment = "fragment";
        d.pipelines.push_back(with);
        render::Command draw;
        draw.pipeline = i;
        draw.count[0] = render::Count::of(3);
        d.passes[0].commands.push_back(draw);
    }
    REQUIRE(render::validate(d) == "");
    return render::put(w, d);
}

// The library's description for models on this board, with other words for its shader's code.
void draw_models(World& w) {
    const auto stored = [&](const std::string& text) { return w.payloads().put(text.data(), text.size(), w.step_number()); };
    render::Shader shader;
    for (const char* name : {"model_vertex", "solid_fragment", "see_through_fragment"})
        shader.entries.push_back({name, shader.entries.empty() ? render::Stage::Vertex : render::Stage::Fragment, {1, 1, 1}, stored(name), {0, 1, 2, 3}});
    shader.params = {{"view", render::ParamKind::Uniform, 0, 0, 0, 0, {}},
                     {"element", render::ParamKind::Storage, 0, 1, 1, 0, {}},
                     {"mesh", render::ParamKind::Storage, 0, 2, 2, 0, {}},
                     {"pictures", render::ParamKind::Texture, 0, 3, 0, 0, {}}};
    shader.spirv = stored("model.slang");
    render::SceneShaders looks;
    looks.models = render::put(w, render::model_description(render::put(w, shader)));
    w.set(w.create(Id{}), looks);
}

// What the main node does, as it comes here.
template <class F> void by_the_main_node(World& w, F&& run) {
    const Author own = w.author(), main_node{kNodeDevice, sync::kSyncAgent};
    w.set_author(main_node);
    run();
    w.collect(main_node);
    w.set_author(own);
}

Placement scaled(float scale) {
    Placement at;
    at.scale = {scale, scale, 1};
    return at;
}

Placement at_x(double x) {
    Placement out;
    out.pos = {x, 0, 0};
    return out;
}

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
    // Counted, since a busy machine takes long for anything.
    std::atomic<int> made_by_the_drawings{0};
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
    const render::PayloadView decode = *screen.renderer.views().find(render::kImageView);
    screen.renderer.views().add(render::kImageView, [&, decode, draws = std::this_thread::get_id()](std::span<const std::byte> payload, render::GpuData& out, std::string& error) {
        made_by_the_drawings += std::this_thread::get_id() == draws;
        return decode(payload, out, error);
    });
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
    CHECK(made_by_the_drawings.load() == 0);
    b.check_no_step_waited();
}

TEST_CASE("loading: every frame shows a photo or the area over its box, never both, and the area stays when its file can't be decoded") {
    constexpr int kAfter = 20;
    // The end of a PNG, and some of its pixels.
    constexpr size_t kCut = 20;
    Id photo, torn;
    Reopened b(
        [&](World& w, Id root) {
            std::vector<unsigned char> png = picture_of_width(5);
            photo = image::create(w, png.data(), png.size(), Placement{}, root);
            // Its size can be read, its pixels can't.
            png = picture_of_width(6);
            torn = image::create(w, png.data(), png.size() - kCut, Placement{}, root);
        },
        milliseconds(20));
    REQUIRE((photo && torn));
    Screened screen(b);
    const render::GpuScene& scene = screen.renderer.scene();
    const auto shows = [&](Id id, render::ItemKind kind) {
        const std::vector<render::Segment> run = scene.segments_of(id);
        const auto of_kind = [&](uint32_t item) { return scene.items()[item].kind == uint32_t(kind); };
        return !run.empty() && std::any_of(scene.order().begin() + run[0].begin, scene.order().begin() + run[0].end, of_kind);
    };
    int with_area = 0, after = 0, told = 0;
    std::string why;
    b.step();
    screen.draw();
    CHECK(b.until([&] {
        const render::RenderResult drawn = screen.frame();
        for (const Change& c : b.w->step_changes()) told += c.type == b.w->type<RenderFailure>();
        const bool area = shows(photo, render::ItemKind::Outline), picture = shows(photo, render::ItemKind::Image);
        CHECK(area != picture);
        CHECK(shows(torn, render::ItemKind::Outline));
        CHECK(screen.areas() == uint32_t(area) + 1);
        with_area += area;
        for (const render::Refusal& r : drawn.refused)
            if (r.element == torn && !r.loading) why = r.reason;
        after += picture && !why.empty();
        // Made again, it has the same reason, which isn't written again.
        if (after == kAfter / 2) b.w->set(torn, image::Image(*b.w->get<image::Image>(torn)));
        return after == kAfter || screen.frames > 2000;
    }));
    CHECK(with_area > 0);
    CHECK(after == kAfter);
    CHECK(told == 1);
    REQUIRE(b.w->has<RenderFailure>(torn));
    CHECK(std::string(b.w->get<RenderFailure>(torn)->why) == std::string(model::kItsFile) + "can't be drawn here: " + why);
}

TEST_CASE("loading: the areas of a thousand photos on their way are one draw") {
    constexpr int kPhotos = 1000;
    Reopened b([&](World& w, Id root) {
        for (int i = 0; i < kPhotos; ++i) {
            const std::vector<unsigned char> png = picture(i);
            image::create(w, png.data(), png.size(), at_x(i * 5), root);
        }
    });
    Screened screen(b);
    b.step();
    screen.draw();
    CHECK(screen.areas() == kPhotos);
    CHECK(screen.renderer.scene().segments({}).size() == 1);
}

TEST_CASE("loading: a stroke and a text show no area while they are on their way") {
    Id words, stroke;
    Reopened b([&](World& w, Id root) {
        const std::vector<std::byte> font = read_asset("fonts/InterVariable.ttf");
        words = text::create(w, "Hello", text::add_font(w, font.data(), font.size()), text::Style{}, Placement{}, root);
        stroke = ink::create(w, line(200, 50), ink::Brush{}, {}, Placement{}, root);
    });
    Screened screen(b);
    const render::GpuScene& scene = screen.renderer.scene();
    int waited = 0;
    CHECK(b.until([&] {
        screen.frame();
        const bool here = !scene.segments_of(words).empty() && !scene.segments_of(stroke).empty();
        waited += !here;
        CHECK(screen.areas() == 0);
        return here;
    }));
    CHECK(waited > 0);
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

TEST_CASE("loading: what code asks for and is read already is there at once, ahead of its turn, and counts to the 500 that the next dv.payloads takes") {
    AllRead b;
    for (auto h = b.asked.rbegin(); h != b.asked.rend(); ++h) b.p.held(*h, b.w->step_number());
    CHECK(b.there() == kTakenAtOnce);
    CHECK(b.p.has(b.asked[size_t(AllRead::kFiles - 100)]));
    CHECK_FALSE(b.p.has(b.asked[size_t(AllRead::kFiles - 2 * kTakenAtOnce)]));
    b.w->step();
    CHECK(b.there() == kTakenAtOnce);
    b.w->step();
    CHECK(b.there() == 2 * kTakenAtOnce);
    CHECK(b.files.by_the_steps == 0);
}

TEST_CASE("loading: between two runs of dv.payloads no more than 500 payloads come in, however many a later system of the step asks for") {
    AllRead b;
    library_system(*b.w, "dv.sync.send", [&b](World& w) {
        for (const Hash128 h : b.asked) b.p.held(h, w.step_number());
    });
    b.w->step();
    CHECK(b.there() == 2 * kTakenAtOnce);
    b.w->step();
    CHECK(b.there() == 3 * kTakenAtOnce);
    CHECK(b.files.by_the_steps == 0);
}

TEST_CASE("loading: a stroke whose outline comes in ahead of its turn has its bounds in the next step, and others as soon as another outline takes its place") {
    constexpr int kStrokes = 4 * kTakenAtOnce;
    std::vector<Id> strokes;
    Reopened b(
        [&](World& w, Id root) {
            for (int i = 0; i < kStrokes; ++i) {
                std::vector<ink::Sample> bent = line(5, 0);
                bent[2].y = 1 + float(i) / 4;
                strokes.push_back(ink::create(w, bent, ink::Brush{}, {}, Placement{}, root));
            }
        },
        milliseconds(0));
    b.step();
    REQUIRE(all_read(*b.files, strokes.size()));
    b.step();
    std::vector<Id> waiting;
    std::copy_if(strokes.begin(), strokes.end(), std::back_inserter(waiting), [&](Id id) { return !b.shown(id); });
    REQUIRE(waiting.size() > size_t(kTakenAtOnce));
    const Id late = waiting[waiting.size() / 2];
    CHECK(b.w->payloads().held(b.w->get<ink::Stroke>(late)->outline, b.w->step_number()));
    CHECK_FALSE(b.shown(late));
    b.step();
    REQUIRE(b.shown(late));

    const Id other = *std::find_if(strokes.begin(), strokes.end(), [&](Id id) { return id != late && b.shown(id); });
    const auto height = [&](Id id) { return b.w->get<Bounds>(id)->max.y; };
    REQUIRE(height(late) != height(other));
    const ink::Stroke others = *b.w->get<ink::Stroke>(other);
    b.w->set(late, others);
    b.step();
    CHECK(height(late) == height(other));
    CHECK(b.files->by_the_steps == 0);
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

TEST_CASE("loading: a big picture goes to the device in what time a display's frames have for it, and the one before is shown until all of it is there") {
    constexpr int kWidth = 2000, kHeight = 3000;
    constexpr size_t kPixels = size_t(kWidth) * kHeight * 4;
    Id shown;
    Reopened b([&](World& w, Id root) {
        const auto small = picture_of_width(5), big = picture_of_width(kWidth, kHeight);
        shown = image::create(w, small.data(), small.size(), Placement{}, root);
        w.set(w.create(root), Album{w.payloads().put(big.data(), big.size(), w.step_number()), {}});
    });
    Hash128 big;
    b.w->query<const Album>().each([&](Id, const Album& a) { big = a.second; });
    Screened screen(b);
    const auto frame = [&] { return screen.frame(); };
    REQUIRE(b.until([&] {
        frame();
        return screen.pictures(5) == 1;
    }));

    screen.device.each_megabyte = milliseconds(1);
    screen.device.bytes_written = 0;
    b.w->set(shown, image::Image{big, kWidth, kHeight, 4, 0});
    size_t missing = 0, most = 0;
    CHECK(b.until([&] {
        const size_t before = screen.device.bytes_written;
        const render::RenderResult drawn = frame();
        most = std::max(most, screen.device.bytes_written - before);
        missing += drawn.scene_items != 1 || !drawn.refused.empty();
        return screen.device.bytes_written >= kPixels;
    }));
    MESSAGE("at most " << most << " of " << kPixels << " bytes in a frame");
    CHECK(missing == 0);
    CHECK(most < kPixels / 3);
    for (int i = 0; i < 3; ++i) {
        b.step();
        CHECK(frame().scene_items == 1);
    }
    CHECK(screen.device.bytes_written == kPixels);
    CHECK(screen.pictures(kWidth) == 1);
    b.check_no_step_waited();
}

TEST_CASE("loading: while a texture and a buffer of a description change, every frame is drawn from whole ones, the old until the new are") {
    constexpr int kWidth = 2000, kHeight = 3000;
    constexpr size_t kBytes = size_t(10) << 20;
    Id shown;
    Album next;
    Reopened b([&](World& w, Id root) {
        const auto keep = [&](const auto& bytes) { return w.payloads().put(bytes.data(), bytes.size(), w.step_number()); };
        shown = w.create(root);
        w.set(shown, Placement{});
        w.set(shown, Album{keep(picture_of_width(5)), keep(std::vector<std::byte>(16, std::byte(1)))});
        w.set(w.create(root), next = {keep(picture_of_width(kWidth, kHeight)), keep(std::vector<std::byte>(kBytes, std::byte(2)))});
        const auto of_album = [](const char* field, const char* view) { return render::WorldBinding{render::Source::Payload, Reflect<Album>::name, field, view}; };
        const render::Description d = draws_from(w, render::Scope::Element,
            {from_world("picture", render::Kind::Texture, of_album("second", render::kImageView)), from_world("bytes", render::Kind::Buffer, of_album("third", render::kBytesView))});
        REQUIRE(render::validate(d) == "");
        w.set(shown, RenderDescription{render::put(w, d)});
    }, milliseconds(1));
    Screened screen(b);
    PictureDevice& device = screen.device;
    REQUIRE(b.until([&] { return screen.frame().drawn == 1; }));
    const std::map<std::string, render::DeviceHandle> old = device.drawn_from;
    REQUIRE(old.size() == 2);

    device.each_megabyte = milliseconds(1);
    b.w->set(shown, next);
    int in_between = 0;
    std::map<std::string, render::DeviceHandle> now;
    CHECK(b.until([&] {
        device.drawn_from.clear();
        REQUIRE(screen.frame().drawn == 1);
        now = device.drawn_from;
        REQUIRE(now.size() == 2);
        for (const auto& [name, handle] : now) REQUIRE(device.filled.at(handle).whole());
        const bool both = now.at("picture") != old.at("picture") && now.at("bytes") != old.at("bytes");
        in_between += !both;
        return both;
    }));
    CHECK(in_between > 3);
    CHECK(device.widths.at(now.at("picture")) == kWidth);
    CHECK(device.filled.at(now.at("bytes")).room == kBytes);
}

TEST_CASE("loading: pictures that wait long for their turn all get it, each is sent once, and one at a time has room on the device") {
    constexpr int kPictures = 8, kSide = 2000;
    constexpr size_t kPixels = size_t(kSide) * kSide * 4;
    Reopened b([](World&, Id) {}, milliseconds(1));
    Screened screen(b);
    std::vector<unsigned char> png = picture_of_width(kSide, kSide);
    for (int i = 0; i < kPictures; ++i) {
        png.push_back(uint8_t(i));
        REQUIRE(image::create(*b.w, png.data(), png.size(), Placement{}, b.lib->root()));
    }
    b.step();
    screen.frame();
    REQUIRE(b.until([&] { return nothing_loads(*b.w); }));
    screen.device.each_megabyte = milliseconds(2);
    uint32_t shown = 0;
    std::ptrdiff_t most_unfilled = 0;
    // One that is dropped and sent again would go on for ever.
    CHECK(b.until([&] {
        shown = screen.frame().scene_items;
        const auto unfilled = [&](const auto& texture) { return screen.device.widths.contains(texture.first) && texture.second.room == kPixels && !texture.second.whole(); };
        most_unfilled = std::max(most_unfilled, std::count_if(screen.device.filled.begin(), screen.device.filled.end(), unfilled));
        return shown == kPictures || screen.device.bytes_written > 2 * kPictures * kPixels;
    }));
    MESSAGE(shown << " pictures shown after " << screen.frames << " frames, " << screen.pictures(kSide) << " begun, " << screen.device.bytes_written << " bytes sent");
    CHECK(shown == kPictures);
    CHECK(screen.pictures(kSide) == kPictures);
    CHECK(screen.device.bytes_written / kPixels == kPictures);
    CHECK(most_unfilled == 1);
}

TEST_CASE("loading: only so many pictures are decoded as wait for their turn, however many there are") {
    constexpr int kPictures = 5, kWidth = 4000, kHeight = 6000;
    constexpr size_t kPixels = size_t(kWidth) * kHeight * 4;
    Reopened b([&](World& w, Id root) {
        std::vector<unsigned char> png = picture_of_width(kWidth, kHeight);
        for (int i = 0; i < kPictures; ++i) {
            png.push_back(uint8_t(i));
            REQUIRE(image::create(w, png.data(), png.size(), Placement{}, root));
        }
    }, milliseconds(1));
    Screened screen(b);
    screen.device.each_megabyte = milliseconds(6);
    uint32_t shown = 0;
    size_t most = 0;
    CHECK(b.until([&] {
        shown = screen.frame().scene_items;
        most = std::max(most, screen.renderer.stats().made_bytes);
        return shown == kPictures || screen.device.bytes_written > 2 * kPictures * kPixels;
    }));
    MESSAGE("at most " << double(most) / double(kPixels) << " pictures decoded and not all sent, " << shown << " shown after " << screen.frames << " frames");
    CHECK(shown == kPictures);
    CHECK(most > 0);
    CHECK(most <= 2 * kPixels);
}

TEST_CASE("loading: what fits in one piece doesn't wait for a big picture that is there in part, and is in the very next frame when it changes here") {
    constexpr int kWidth = 2000, kHeight = 3000, kFrames = 15;
    bool here = false;
    SUBCASE("changed here") { here = true; }
    SUBCASE("changed elsewhere") {}
    Reopened b([](World&, Id) {}, milliseconds(1));
    Screened screen(b);
    Chart chart(*b.w, b.lib->root());
    REQUIRE(b.until([&] { return screen.frame().drawn == 1; }));
    const std::vector<unsigned char> png = picture_of_width(kWidth, kHeight);
    by_the_main_node(*b.w, [&] { image::create(*b.w, png.data(), png.size(), Placement{}, b.lib->root()); });
    b.step();
    screen.frame();
    REQUIRE(b.until([&] { return nothing_loads(*b.w); }));

    // There is a piece in each frame, which takes longer than all the time that a frame has.
    screen.device.each_megabyte = milliseconds(4);
    int newest = 0;
    for (uint32_t number = 1; number <= kFrames; ++number) {
        if (here) chart.change(number);
        else by_the_main_node(*b.w, [&] { chart.change(number); });
        b.step();
        CHECK(screen.frame().drawn == 1);
        newest += Chart::drawn(screen.device) == number;
    }
    REQUIRE(screen.pictures(kWidth) == 1);
    CHECK(screen.device.bytes_written < size_t(kWidth) * kHeight * 4);
    MESSAGE("the newest in " << newest << " of " << kFrames << " frames");
    CHECK(newest >= (here ? kFrames : kFrames / 4));
}

TEST_CASE("loading: payloads that another machine changes in every step all have their turn, also when a frame has time for one of them") {
    constexpr uint32_t kCharts = 4, kFrames = 15, kApart = 1000;
    constexpr size_t kEach = size_t(1) << 20;
    Reopened b([](World&, Id) {}, milliseconds(1));
    Screened screen(b);
    std::vector<Chart> charts;
    by_the_main_node(*b.w, [&] {
        for (uint32_t i = 0; i < kCharts; ++i) charts.emplace_back(*b.w, b.lib->root(), kEach).change(i * kApart);
    });
    REQUIRE(b.until([&] { return screen.frame().drawn == kCharts; }));
    screen.device.each_megabyte = milliseconds(4);
    std::set<uint32_t> newer;
    for (uint32_t change = 1; change <= kFrames; ++change) {
        by_the_main_node(*b.w, [&] {
            for (uint32_t i = 0; i < kCharts; ++i) charts[i].change(i * kApart + change);
        });
        b.step();
        screen.device.all_drawn_from.clear();
        CHECK(screen.frame().drawn == kCharts);
        for (render::DeviceHandle h : screen.device.all_drawn_from["bytes"])
            if (const uint32_t number = screen.device.number.at(h); number % kApart) newer.insert(number / kApart);
    }
    MESSAGE(newer.size() << " of " << kCharts << " have shown something newer after " << kFrames << " frames");
    CHECK(newer.size() == kCharts);
}

TEST_CASE("loading: what was sent in the meantime takes no turn from an entity that still waits for one") {
    constexpr uint32_t kAlways = 2, kAll = 26, kFrames = 4, kApart = 1000;
    constexpr size_t kEach = size_t(1) << 20;
    Reopened b([](World&, Id) {}, milliseconds(1));
    Screened screen(b);
    std::vector<Chart> charts;
    by_the_main_node(*b.w, [&] {
        for (uint32_t i = 0; i < kAll; ++i) charts.emplace_back(*b.w, b.lib->root(), kEach).change(i * kApart);
    });
    REQUIRE(b.until([&] { return screen.frame().drawn == kAll; }));
    screen.device.each_megabyte = milliseconds(4);
    const auto change = [&](uint32_t from, uint32_t end, uint32_t to) {
        by_the_main_node(*b.w, [&] {
            for (uint32_t i = from; i < end; ++i) charts[i].change(i * kApart + to);
        });
        b.step();
    };
    std::set<uint32_t> newer;
    const auto frame = [&](uint32_t than) {
        screen.device.all_drawn_from.clear();
        CHECK(screen.frame().drawn == kAll);
        for (render::DeviceHandle h : screen.device.all_drawn_from["bytes"])
            if (const uint32_t number = screen.device.number.at(h); number % kApart > than) newer.insert(number / kApart);
        return newer.size();
    };
    change(kAlways, kAll, 1);
    REQUIRE(b.until([&] { return frame(0) == kAll - kAlways; }));
    newer.clear();
    for (uint32_t i = 1; i <= kFrames; ++i) {
        change(0, kAlways, 1 + i);
        frame(1);
    }
    MESSAGE(newer.size() << " of the " << kAlways << " that go on changing have shown something newer after " << kFrames << " frames");
    CHECK(newer.size() == kAlways);
}

TEST_CASE("loading: a big picture gets a piece in every frame, however much comes that fits in one piece") {
    constexpr int kCharts = 40, kFrames = 10;
    constexpr size_t kEach = size_t(1) << 20;
    Reopened b([](World&, Id) {}, milliseconds(1));
    Screened screen(b);
    const std::vector<unsigned char> png = picture_of_width(2000, 3000);
    by_the_main_node(*b.w, [&] { image::create(*b.w, png.data(), png.size(), Placement{}, b.lib->root()); });
    b.step();
    screen.frame();
    REQUIRE(b.until([&] { return nothing_loads(*b.w); }));
    screen.device.each_megabyte = milliseconds(2);
    by_the_main_node(*b.w, [&] {
        for (uint32_t i = 0; i < kCharts; ++i) Chart(*b.w, b.lib->root(), kEach).change(i + 1);
    });
    int with_a_piece = 0;
    uint32_t drawn = 0;
    for (int i = 0; i < kFrames; ++i) {
        const size_t before = screen.device.bytes_written;
        b.step();
        drawn = screen.frame().drawn;
        with_a_piece += screen.device.bytes_written > before;
    }
    MESSAGE("a piece in " << with_a_piece << " of " << kFrames << " frames, beside " << drawn << " charts");
    CHECK(with_a_piece == kFrames);
    CHECK(drawn >= kFrames / 2);
    CHECK(drawn < kCharts);
}

TEST_CASE("loading: what fits in one piece needs no room among the big pictures that are decoded ahead") {
    std::atomic<bool> go_on{false};
    Reopened b([](World&, Id) {}, milliseconds(1));
    Screened screen(b);
    Chart chart(*b.w, b.lib->root());
    REQUIRE(b.until([&] { return screen.frame().drawn == 1; }));
    const auto takes_long = [&](std::span<const std::byte>, render::GpuData&, std::string&) {
        for (int waited = 0; !go_on && waited < 10'000; ++waited) std::this_thread::sleep_for(milliseconds(1));
        return false;
    };
    screen.renderer.views().add(render::kImageView, takes_long, [](std::span<const std::byte>) { return uint64_t(390) << 20; });
    by_the_main_node(*b.w, [&] { image::create(*b.w, kRedPng, sizeof(kRedPng), Placement{}, b.lib->root()); });
    b.step();
    screen.frame();
    REQUIRE_FALSE(nothing_loads(*b.w));
    by_the_main_node(*b.w, [&] { chart.change(7); });
    b.step();
    for (int i = 0; i < 5; ++i) screen.frame();
    CHECK_FALSE(nothing_loads(*b.w));
    CHECK(Chart::drawn(screen.device) == 7);
    go_on = true;
}

TEST_CASE("loading: a model, photos and strokes of one board each have their turn, and the model is drawn once all of it is there") {
    constexpr size_t kPhotos = 4, kStrokes = 100;
    constexpr size_t kPiece = size_t(1) << 20;
    const std::string pictured = R"({"pbrMetallicRoughness":{"baseColorTexture":{"index":0}}})";
    Reopened b([&](World& w, Id root) {
        const std::vector<std::byte> file = gltf::glb({gltf::rectangle({-10, -10}, {10, 10}, 0, pictured)}, {picture_of_width(1000, 1000)});
        model::create(w, file.data(), file.size(), {}, root);
        for (size_t i = 0; i < kPhotos; ++i) {
            const std::vector<unsigned char> photo = picture_of_width(700 + int(i), 700);
            image::create(w, photo.data(), photo.size(), at_x(1000 * double(i + 1)), root);
        }
        for (size_t i = 0; i < kStrokes; ++i) ink::create(w, line(20, float(i)), ink::Brush{}, {}, at_x(double(i)), root);
        load_all(w);
    }, milliseconds(1));
    draw_models(*b.w);
    Screened screen(b);
    screen.view.screen = kWholeBoard;
    screen.device.each_megabyte = milliseconds(2);
    size_t most = 0;
    int model_at = 0, strokes_at = 0;
    CHECK(b.until([&] {
        const size_t before = screen.device.bytes_written, items = screen.renderer.scene().order().size();
        screen.device.drawn_from.clear();
        screen.frame();
        most = std::max(most, screen.device.bytes_written - before);
        const bool model = screen.device.drawn_from.contains("mesh");
        if (model)
            for (const char* part : {"mesh", "pictures"}) CHECK(screen.device.filled.at(screen.device.drawn_from.at(part)).whole());
        if (model && !model_at) model_at = screen.frames;
        if (items >= kStrokes && !strokes_at) strokes_at = screen.frames;
        return (model && items == kStrokes + kPhotos) || screen.frames > 1000;
    }));
    MESSAGE("all strokes after " << strokes_at << " frames, the model after " << model_at << ", all after " << screen.frames << "; at most " << most << " bytes of pictures in a frame");
    CHECK(strokes_at > 0);
    CHECK(strokes_at < screen.frames);
    CHECK(model_at > 0);
    CHECK(screen.renderer.scene().order().size() == kStrokes + kPhotos);
    CHECK(most <= 3 * kPiece);
}

TEST_CASE("loading: small payloads that come all at once are copied as the frames have time for them") {
    constexpr uint32_t kCharts = 40;
    constexpr size_t kEach = size_t(1) << 20;
    Reopened b([](World&, Id) {}, milliseconds(1));
    Screened screen(b);
    uint32_t copied = 0;
    screen.renderer.views().add(render::kBytesView, [&](std::span<const std::byte> payload, render::GpuData& out, std::string&) {
        ++copied;
        std::this_thread::sleep_for(milliseconds(1));
        out.kind = render::Kind::Buffer;
        out.bytes.assign(payload.begin(), payload.end());
        return true;
    });
    by_the_main_node(*b.w, [&] {
        for (uint32_t i = 0; i < kCharts; ++i) Chart(*b.w, b.lib->root(), kEach).change(i + 1);
    });
    uint32_t drawn = 0, most = 0;
    CHECK(b.until([&] {
        const uint32_t before = copied;
        drawn = screen.frame().drawn;
        most = std::max(most, copied - before);
        return drawn == kCharts || screen.frames > 1000;
    }));
    MESSAGE("at most " << most << " of " << kCharts << " copied in a frame, all drawn after " << screen.frames << " frames");
    CHECK(drawn == kCharts);
    CHECK(most < kCharts / 4);
}

TEST_CASE("loading: once a picture is on the device its copy in memory is given back beside the frames, however small it is") {
    Reopened b([](World&, Id) {}, milliseconds(1));
    Screened screen(b);
    const auto png = picture_of_width(300, 200);
    by_the_main_node(*b.w, [&] { image::create(*b.w, png.data(), png.size(), Placement{}, b.lib->root()); });
    b.step();
    screen.frame();
    REQUIRE(b.until([&] { return nothing_loads(*b.w); }));
    REQUIRE(screen.pictures(300) == 0);
    screen.frame();
    REQUIRE(screen.pictures(300) == 1);
    CHECK_FALSE(nothing_loads(*b.w));
}

TEST_CASE("loading: a picture for no display has all its photos once they are decoded, however many bytes that is") {
    constexpr int kPictures = 5, kWidth = 4000, kHeight = 6000;
    Reopened b([](World&, Id) {}, milliseconds(1));
    Screened screen(b);
    std::vector<unsigned char> png = picture_of_width(kWidth, kHeight);
    for (int i = 0; i < kPictures; ++i) {
        png.push_back(uint8_t(i));
        REQUIRE(image::create(*b.w, png.data(), png.size(), Placement{}, b.lib->root()));
    }
    b.step();
    CHECK(screen.draw().scene_items == 0);
    REQUIRE(b.until([&] { return nothing_loads(*b.w); }));
    b.step();
    CHECK(screen.draw().scene_items == kPictures);
}

TEST_CASE("loading: a picture that the device has no memory for is tried again") {
    Reopened b([](World&, Id) {}, milliseconds(1));
    Screened screen(b);
    const auto add = [&](int width) {
        const auto png = picture_of_width(width);
        image::create(*b.w, png.data(), png.size(), Placement{}, b.lib->root());
    };
    const auto all_shown = [](const render::RenderResult& drawn, uint32_t items) { return drawn.scene_items == items && drawn.refused.empty(); };
    add(5);
    REQUIRE(b.until([&] { return all_shown(screen.frame(), 1); }));
    screen.device.no_memory_for = 1;
    add(6);
    bool refused = false, shown = false;
    CHECK(b.until([&] {
        const render::RenderResult drawn = screen.frame();
        refused |= std::any_of(drawn.refused.begin(), drawn.refused.end(), [](const render::Refusal& r) { return !r.loading; });
        shown = all_shown(drawn, 2);
        return shown || screen.frames > 500;
    }));
    CHECK(refused);
    CHECK(shown);
    CHECK(screen.pictures(6) == 1);
}

TEST_CASE("loading: a picture that can't be decoded is decoded once, however long it is in view") {
    constexpr int kFrames = 300;
    std::atomic<int> decoded{0};
    Reopened b([](World&, Id) {}, milliseconds(1));
    Screened screen(b);
    screen.renderer.views().add(render::kImageView, [&](std::span<const std::byte>, render::GpuData&, std::string& error) {
        ++decoded;
        error = "broken";
        return false;
    });
    const Id broken = image::create(*b.w, kRedPng, sizeof(kRedPng), Placement{}, b.lib->root());
    const auto refused = [&](const render::RenderResult& drawn) {
        return std::any_of(drawn.refused.begin(), drawn.refused.end(), [&](const render::Refusal& r) { return r.element == broken && r.reason == "broken"; });
    };
    REQUIRE(b.until([&] { return refused(screen.frame()); }));
    int told = 0;
    for (int i = 0; i < kFrames; ++i) {
        b.step();
        told += refused(screen.frame());
    }
    CHECK(told == kFrames);
    CHECK(decoded == 1);
}

TEST_CASE("loading: a picture that an entity shows through another component comes to it also when the one that asked first is deleted") {
    Reopened b([](World&, Id) {}, milliseconds(1));
    Screened screen(b);
    screen.show(*b.w, {picture_from("picture", Reflect<image::Image>::name, "encoded"), picture_from("second", Reflect<Album>::name, "second")});
    const auto add = [&](int width, int height) {
        Id out;
        const auto png = picture_of_width(width, height);
        by_the_main_node(*b.w, [&] { out = image::create(*b.w, png.data(), png.size(), Placement{}, b.lib->root()); });
        return out;
    };
    const auto decoded = [&] {
        b.step();
        screen.frame();
        CHECK(b.until([&] { return nothing_loads(*b.w); }));
        b.step();
    };
    const Id small = add(5, 1);
    REQUIRE(b.until([&] { return screen.frame().scene_items == 1; }));
    // While the big one is being sent, the next has to wait.
    screen.device.each_megabyte = milliseconds(2);
    add(2000, 3000);
    decoded();
    screen.frame();
    REQUIRE(screen.pictures(2000) == 1);
    const Id first = add(400, 800);
    decoded();
    by_the_main_node(*b.w, [&] {
        const Id both = b.w->create(b.lib->root());
        b.w->set(both, Placement{});
        b.w->set(both, *b.w->get<image::Image>(small));
        b.w->set(both, Album{b.w->get<image::Image>(first)->encoded, {}});
    });
    decoded();
    by_the_main_node(*b.w, [&] { b.w->destroy(first); });
    REQUIRE(screen.pictures(400) == 0);
    uint32_t shown = 0;
    CHECK(b.until([&] { return (shown = screen.frame().scene_items) == 3 || screen.frames > 300; }));
    CHECK(shown == 3);
}

TEST_CASE("loading: a picture that is added here is sent first, then the nearest to the view, and one that is deleted isn't") {
    Reopened b([](World&, Id) {}, milliseconds(1));
    Screened screen(b);
    screen.view.screen = kWholeBoard;
    const auto add = [&](int width, int height, double x) {
        const auto png = picture_of_width(width, height);
        return image::create(*b.w, png.data(), png.size(), at_x(x), b.lib->root());
    };
    const auto decoded = [&] {
        b.step();
        screen.frame();
        CHECK(b.until([&] { return nothing_loads(*b.w); }));
        b.step();
    };
    // While the first is being sent, the others wait, as each is more than a piece.
    screen.device.each_megabyte = milliseconds(2);
    by_the_main_node(*b.w, [&] { add(2000, 3000, 0); });
    decoded();
    screen.frame();
    REQUIRE(screen.sent() == std::vector<uint32_t>{2000});
    Id deleted;
    by_the_main_node(*b.w, [&] {
        add(301, 1000, 3000);
        deleted = add(302, 1000, 4000);
        add(303, 1000, 5000);
    });
    decoded();
    by_the_main_node(*b.w, [&] {
        add(202, 1400, 2000);
        add(201, 1400, 1000);
    });
    decoded();
    add(100, 2800, 9000);
    decoded();
    by_the_main_node(*b.w, [&] { b.w->destroy(deleted); });
    REQUIRE(screen.sent().size() == 1);
    uint32_t shown = 0;
    CHECK(b.until([&] { return (shown = screen.frame().scene_items) == 6; }));
    std::string sent;
    for (uint32_t width : screen.device.written)
        if (width > 1) sent += std::to_string(width) + " ";
    CHECK(sent == "2000 100 201 202 301 303 ");
}

TEST_CASE("loading: a photo has as many pixels on the device as it shows, and when the view comes closer the sharper one takes over once all of it is there") {
    constexpr int kWidth = 4000, kHeight = 3000;
    Reopened b([&](World& w, Id root) {
        const auto photo = picture_of_width(kWidth, kHeight);
        image::create(w, photo.data(), photo.size(), scaled(0.125f), root);
    }, milliseconds(1));
    Screened screen(b);
    screen.draw_images(*b.w);
    REQUIRE(b.until([&] { return screen.frame().scene_items == 1; }));
    REQUIRE(screen.width() == kWidth / 8);
    CHECK(screen.device.filled.at(screen.drawn()).room == size_t(kWidth / 8) * (kHeight / 8) * 4);

    screen.view.zoom = 8;
    screen.device.each_megabyte = milliseconds(1);
    size_t most = 0;
    int less_sharp = 0;
    CHECK(b.until([&] {
        const size_t before = screen.device.bytes_written;
        const render::RenderResult drawn = screen.frame();
        REQUIRE(drawn.scene_items == 1);
        REQUIRE(drawn.refused.empty());
        REQUIRE(screen.device.filled.at(screen.drawn()).whole());
        most = std::max(most, screen.device.bytes_written - before);
        less_sharp += screen.width() == kWidth / 8;
        return screen.width() == kWidth;
    }));
    MESSAGE("less sharp for " << less_sharp << " frames, at most " << most << " bytes in a frame");
    CHECK(less_sharp > 3);
    CHECK(most < size_t(kWidth) * kHeight * 4 / 4);
    CHECK(screen.sent() == std::vector<uint32_t>{kWidth / 8, kWidth});
}

TEST_CASE("loading: at the border between two sizes a photo doesn't change back and forth, and far away it gives its memory back") {
    Reopened b([](World&, Id) {}, milliseconds(1));
    Screened screen(b);
    screen.draw_images(*b.w);
    Gate gate(screen.renderer.views());
    const auto photo = picture_of_width(1024, 512);
    image::create(*b.w, photo.data(), photo.size(), Placement{}, b.lib->root());
    b.step();
    const auto show = [&](float zoom) {
        screen.view.zoom = zoom;
        b.step();
        CHECK(screen.frame().scene_items == 1);
    };
    int frames = 0;
    REQUIRE(b.until([&] {
        screen.view.zoom = frames++ % 2 ? 0.24f : 0.26f;
        return screen.frame().scene_items == 1;
    }));
    REQUIRE(screen.width() == 512);
    for (int i = 0; i < 40; ++i) {
        show(i / 4 % 2 ? 0.26f : 0.24f);
        b.until([&] { return nothing_loads(*b.w); });
        CHECK(screen.width() == 512);
    }
    CHECK(screen.sent() == std::vector<uint32_t>{512});

    const render::DeviceHandle larger = screen.drawn();
    CHECK(b.until([&] {
        show(0.06f);
        return screen.width() == 64;
    }));
    for (uint64_t i = 0; i <= render::kKeepRenderings; ++i) show(0.06f);
    CHECK_FALSE(screen.device.filled.contains(larger));
    CHECK(screen.width() == 64);

    // The size that is on its way counts as well.
    gate.shut(true);
    for (const float zoom : {0.26f, 0.24f, 0.26f, 0.24f}) show(zoom);
    gate.shut(false);
    for (int i = 0; i < 40; ++i) {
        b.until([&] { return nothing_loads(*b.w); });
        show(0.24f);
    }
    CHECK(screen.width() == 512);
    CHECK(gate.began() == std::vector<uint32_t>{1, 4, 1});
}

TEST_CASE("loading: only the photos in view have all their pixels once the view is close, the others once it comes to them") {
    constexpr double kFar = 100000;
    // The last one goes to the device in one piece, so it is there with all its pixels wherever it is.
    constexpr uint32_t kNear = 2048, kElsewhere = 2400, kSmall = 500;
    bool opened_close = false;
    SUBCASE("a board that opens far away, and is zoomed in on") {}
    SUBCASE("a board that opens close up") { opened_close = true; }
    Reopened b([&](World& w, Id root) {
        for (const uint32_t width : {kNear, kElsewhere, kSmall}) {
            const auto photo = picture_of_width(int(width), 512);
            image::create(w, photo.data(), photo.size(), at_x(width == kNear ? 0 : kFar), root);
        }
    }, milliseconds(1));
    Screened screen(b);
    screen.view.zoom = opened_close ? 1 : 0.125f;
    REQUIRE(b.until([&] { return screen.frame().scene_items == 3; }));
    CHECK(screen.pictures(opened_close ? kNear : kNear / 8) == 1);
    CHECK(screen.pictures(opened_close ? kElsewhere / 4 : kElsewhere / 8) == 1);
    const auto look = [&] {
        for (int i = 0; i < 20; ++i) {
            b.step();
            CHECK(screen.frame().scene_items == 3);
            b.until([&] { return nothing_loads(*b.w); });
        }
    };
    screen.view.zoom = 1;
    look();
    CHECK(screen.pictures(kNear) == 1);
    CHECK(screen.pictures(kElsewhere) == 0);
    CHECK(screen.pictures(kSmall) == (opened_close ? 1 : 0));
    screen.view.camera.x = kFar;
    look();
    CHECK(screen.pictures(kElsewhere) == 1);
    CHECK(screen.pictures(kSmall) == 1);
}

TEST_CASE("loading: a photo out of view comes small as well when its file is read already, but not taken in yet") {
    constexpr uint32_t kWidth = 2400;
    Id photo;
    Reopened b([&](World& w, Id root) {
        const auto png = picture_of_width(int(kWidth), 512);
        photo = image::create(w, png.data(), png.size(), at_x(100000), root);
    }, milliseconds(0));
    Screened screen(b);
    b.step();
    Payloads& payloads = b.w->payloads();
    const Hash128 file = b.w->get<image::Image>(photo)->encoded;
    CHECK_FALSE(payloads.held(file, b.w->step_number()));
    payloads.loader->hand_over();
    REQUIRE(all_read(*b.files, 1));
    std::this_thread::sleep_for(milliseconds(50));
    REQUIRE_FALSE(payloads.has(file));
    REQUIRE(b.until([&] { return screen.frame().scene_items == 1; }));
    CHECK(screen.sent() == std::vector<uint32_t>{kWidth / 4});
}

TEST_CASE("loading: after a quick zoom the photo one looks at is decoded next, and nothing any more that was asked for on the way") {
    constexpr uint32_t kPhotos = 12, kWidth = 1024;
    Reopened b([&](World& w, Id root) {
        for (uint32_t i = 0; i < kPhotos; ++i) {
            const auto photo = picture_of_width(int(kWidth + i), 512);
            // At the end only the first is in view.
            Placement at;
            at.pos = {0, i ? 40.0 : 0.0, 0};
            image::create(w, photo.data(), photo.size(), at, root);
        }
    }, milliseconds(1));
    Screened screen(b);
    Gate gate(screen.renderer.views());
    screen.view.zoom = 0.125f;
    REQUIRE(b.until([&] { return screen.frame().scene_items == kPhotos; }));
    REQUIRE(gate.began() == std::vector<uint32_t>(kPhotos, 3));
    gate.shut(true);
    for (const float zoom : {0.25f, 0.5f, 1.0f}) {
        screen.view.zoom = zoom;
        screen.frame();
        b.step();
    }
    // By now each thread that decodes holds the first it was given.
    for (int i = 0; i < 20; ++i) b.step();
    const size_t held = gate.began().size();
    REQUIRE(held > kPhotos);
    gate.shut(false);
    REQUIRE(b.until([&] {
        screen.frame();
        return screen.pictures(kWidth) == 1 && nothing_loads(*b.w);
    }));
    const std::vector<uint32_t> began = gate.began();
    REQUIRE(began.size() > held);
    CHECK(began[held] == 0);
    CHECK(began.size() == held + 1);
}

TEST_CASE("loading: a photo that is zoomed in on, left and zoomed in on again gets sharp") {
    constexpr uint32_t kWidth = 1024;
    Reopened b([&](World& w, Id root) {
        const auto photo = picture_of_width(int(kWidth), 512);
        image::create(w, photo.data(), photo.size(), Placement{}, root);
    }, milliseconds(1));
    Screened screen(b);
    Gate gate(screen.renderer.views());
    const auto show = [&](float zoom) {
        screen.view.zoom = zoom;
        const uint32_t shown = screen.frame().scene_items;
        b.step();
        return shown == 1;
    };
    REQUIRE(b.until([&] { return show(0.125f); }));
    // While one is decoded, the sharpest is asked for, and then nobody needs it.
    gate.shut(true);
    REQUIRE(b.until([&] { return show(0.25f) && gate.began().size() == 2; }));
    for (const float zoom : {1.0f, 1.0f, 0.125f}) show(zoom);
    gate.shut(false);
    REQUIRE(b.until([&] { return nothing_loads(*b.w); }));
    CHECK(b.until([&] { return show(1) && screen.pictures(kWidth) == 1; }));
    CHECK(gate.began() == std::vector<uint32_t>{3, 2, 0});
}

TEST_CASE("loading: a photo that shows nothing yet is there as soon as its first version is, however the view zooms meanwhile, and gets sharp after that") {
    constexpr uint32_t kWidth = 1024;
    Reopened b([&](World& w, Id root) {
        const auto photo = picture_of_width(int(kWidth), 512);
        image::create(w, photo.data(), photo.size(), Placement{}, root);
    }, milliseconds(1));
    Screened screen(b);
    screen.draw_images(*b.w);
    Gate gate(screen.renderer.views());
    gate.shut(true);
    const auto frame_at = [&](float zoom) {
        screen.view.zoom = zoom;
        const uint32_t shown = screen.frame().scene_items;
        b.step();
        return shown;
    };
    REQUIRE(b.until([&] {
        frame_at(0.125f);
        return gate.began().size() == 1;
    }));
    SUBCASE("zoomed while it is decoded") {
        for (const float zoom : {0.25f, 0.5f, 1.0f}) frame_at(zoom);
    }
    SUBCASE("zoomed once it is decoded") {}
    gate.shut(false);
    REQUIRE(b.until([&] { return nothing_loads(*b.w); }));
    gate.shut(true);
    uint32_t shown = 0;
    for (int i = 0; i < 5; ++i) shown = frame_at(1);
    REQUIRE(shown == 1);
    CHECK(screen.width() == kWidth / 8);
    gate.shut(false);
    CHECK(b.until([&] {
        CHECK(frame_at(1) == 1);
        return screen.width() == kWidth;
    }));
    CHECK(gate.began() == std::vector<uint32_t>{3, 0});
}

TEST_CASE("loading: a photo that shows nothing yet goes before the sharper version of one that is there, although that one is nearer") {
    constexpr uint32_t kThere = 2048, kNew = 2400;
    Reopened b([&](World& w, Id root) {
        const auto photo = picture_of_width(int(kThere), 1024);
        image::create(w, photo.data(), photo.size(), Placement{}, root);
    }, milliseconds(1));
    Screened screen(b);
    Gate gate(screen.renderer.views());
    screen.view.zoom = 0.125f;
    REQUIRE(b.until([&] { return screen.frame().scene_items == 1; }));
    // Nothing is sent before both are decoded.
    gate.shut(true);
    const auto photo = picture_of_width(int(kNew), 1024);
    by_the_main_node(*b.w, [&] { image::create(*b.w, photo.data(), photo.size(), at_x(20), b.lib->root()); });
    b.step();
    screen.view.zoom = 1;
    for (int i = 0; i < 5; ++i) {
        screen.frame();
        b.step();
    }
    gate.shut(false);
    REQUIRE(b.until([&] { return nothing_loads(*b.w); }));
    REQUIRE(b.until([&] {
        screen.frame();
        return screen.sent().size() == 3;
    }));
    CHECK(screen.sent() == std::vector<uint32_t>{kThere / 8, kNew, kThere});
}

TEST_CASE("loading: a photo stays as it is while the device has no memory for the sharper one") {
    Reopened b([&](World& w, Id root) {
        const auto photo = picture_of_width(1024, 512);
        image::create(w, photo.data(), photo.size(), scaled(0.125f), root);
    }, milliseconds(1));
    Screened screen(b);
    screen.draw_images(*b.w);
    REQUIRE(b.until([&] { return screen.frame().scene_items == 1; }));
    REQUIRE(screen.width() == 128);
    screen.device.no_memory_for = 1;
    screen.view.zoom = 8;
    CHECK(b.until([&] {
        const render::RenderResult drawn = screen.frame();
        REQUIRE(drawn.scene_items == 1);
        REQUIRE(drawn.refused.empty());
        return screen.width() == 1024 || screen.frames > 1000;
    }));
    CHECK(screen.device.no_memory_for == 0);
    CHECK(screen.width() == 1024);
}

TEST_CASE("loading: a sharper photo that nobody needs any more isn't sent") {
    Reopened b([&](World& w, Id root) {
        const auto photo = picture_of_width(1024, 512);
        image::create(w, photo.data(), photo.size(), scaled(0.125f), root);
    }, milliseconds(1));
    Screened screen(b);
    screen.draw_images(*b.w);
    REQUIRE(b.until([&] { return screen.frame().scene_items == 1; }));
    REQUIRE(screen.width() == 128);
    screen.view.zoom = 8;
    screen.frame();
    screen.view.zoom = 1;
    REQUIRE(b.until([&] { return nothing_loads(*b.w); }));
    for (int i = 0; i < 5; ++i) screen.frame();
    CHECK(screen.sent() == std::vector<uint32_t>{128});
}

TEST_CASE("loading: a description of an entity's own gets all pixels of a photo, however small it is") {
    Reopened b([&](World& w, Id root) {
        const auto photo = picture_of_width(1024, 512);
        const Id shown = w.create(root);
        w.set(shown, scaled(0.125f));
        w.set(shown, Album{w.payloads().put(photo.data(), photo.size(), w.step_number()), {}});
        const render::Description d = draws_from(w, render::Scope::Element, {picture_from("picture", Reflect<Album>::name, "second")});
        REQUIRE(render::validate(d) == "");
        w.set(shown, RenderDescription{render::put(w, d)});
    }, milliseconds(1));
    Screened screen(b);
    REQUIRE(b.until([&] { return screen.frame().drawn == 1; }));
    CHECK(screen.width() == 1024);
}

TEST_CASE("loading: a picture of one entity alone, as a node draws it for a stream, has all pixels of its photo, however small the board is shown") {
    render::RenderOptions alone;
    Reopened b([&](World& w, Id root) {
        const auto photo = picture_of_width(1024, 512);
        alone.only = image::create(w, photo.data(), photo.size(), scaled(0.125f), root);
    }, milliseconds(1));
    Screened screen(b);
    screen.draw_images(*b.w);
    REQUIRE(b.until([&] { return screen.draw(alone).refused.empty() && screen.device.drawn_from.contains("picture") && screen.width() > 1; }));
    CHECK(screen.width() == 1024);
}

TEST_CASE("loading: a text keeps its glyphs until the font of its new layout is there") {
    Id words;
    text::Text next;
    size_t glyphs = 0;
    Reopened b([&](World& w, Id root) {
        const auto font = [&](const char* file) {
            const std::vector<std::byte> bytes = read_asset(file);
            return text::add_font(w, bytes.data(), bytes.size());
        };
        words = text::create(w, "Hello", font("fonts/InterVariable.ttf"), text::Style{}, Placement{}, root);
        const Id other = text::create(w, "Goodbye", font("fonts/InterVariable-Italic.ttf"), text::Style{}, Placement{}, root);
        next = *w.get<text::Text>(other);
        glyphs = text::glyph_runs(w, other).glyphs.size();
        w.set(w.create(root), Album{next.layout, next.font});
        w.destroy(other);
    });
    Payloads& payloads = b.w->payloads();
    Screened screen(b);
    REQUIRE(b.until([&] { return screen.draw().scene_items == 5; }));
    // A layout comes with its text, a font only once it is asked for, and no test before may have left this one's face.
    payloads.fetch(next.layout, b.w->step_number());
    REQUIRE(b.until([&] { return payloads.has(next.layout); }));
    text::set_font_cache_bytes(0);
    b.w->set(words, next);
    b.step();
    CHECK(screen.draw().scene_items == 5);
    CHECK_FALSE(payloads.has(next.font));
    size_t others = 0;
    CHECK(b.until([&] {
        const uint32_t items = screen.draw().scene_items;
        others += items != 5 && items != glyphs;
        return items == glyphs;
    }));
    CHECK(others == 0);
    text::set_font_cache_bytes(text::kFontCacheBytes);
    b.check_no_step_waited();
}

TEST_CASE("loading: an image whose payload is cleared doesn't go on showing the old one") {
    Id shown;
    Reopened b([&](World& w, Id root) {
        const auto png = picture_of_width(5);
        shown = image::create(w, png.data(), png.size(), Placement{}, root);
    }, milliseconds(1));
    Screened screen(b);
    REQUIRE(b.until([&] {
        const render::RenderResult drawn = screen.draw();
        return drawn.scene_items == 1 && drawn.refused.empty();
    }));
    b.w->set(shown, image::Image{{}, 5, 1, 4, 0});
    b.step();
    const render::RenderResult drawn = screen.draw();
    REQUIRE(drawn.refused.size() == 1);
    CHECK(drawn.refused[0].element == shown);
}

TEST_CASE("loading: a picture whose entity goes while it is decoded is dropped, and decoded again once another shows it") {
    std::atomic<int> decoded{0};
    std::atomic<bool> go_on{false};
    Id shown;
    Reopened b([&](World& w, Id root) {
        const auto png = picture_of_width(5);
        shown = image::create(w, png.data(), png.size(), Placement{}, root);
    }, milliseconds(1));
    const image::Image picture = *b.w->get<image::Image>(shown);
    Screened screen(b);
    const render::PayloadView decode = *screen.renderer.views().find(render::kImageView);
    screen.renderer.views().add(render::kImageView, [&, decode](std::span<const std::byte> payload, render::GpuData& out, std::string& error) {
        ++decoded;
        for (int waited = 0; !go_on && waited < 10'000; ++waited) std::this_thread::sleep_for(milliseconds(1));
        return decode(payload, out, error);
    });
    REQUIRE(b.until([&] {
        screen.draw();
        return decoded == 1;
    }));
    b.w->destroy(shown);
    b.step();
    go_on = true;
    REQUIRE(b.until([&] { return nothing_loads(*b.w); }));
    screen.draw();
    CHECK(screen.pictures(5) == 0);

    const Id again = b.w->create(b.lib->root());
    b.w->set(again, Placement{});
    b.w->set(again, picture);
    CHECK(b.until([&] {
        screen.draw();
        return screen.pictures(5) == 1;
    }));
    CHECK(decoded == 2);
}

TEST_CASE("loading: a payload there is no memory for counts as one that can't be loaded, and the board goes on") {
    Id shown;
    const auto fill = [&](World& w, Id root) {
        const auto png = picture_of_width(5);
        shown = image::create(w, png.data(), png.size(), Placement{}, root);
    };
    SUBCASE("to read") {
        Reopened b(fill, milliseconds(1));
        const Hash128 h = b.w->get<image::Image>(shown)->encoded;
        std::vector<std::string> said;
        b.w->on_error = [&](const std::string& what) { said.push_back(what); };
        b.files->files = [](Hash128, std::vector<std::byte>&) -> bool { throw std::bad_alloc(); };
        b.w->payloads().fetch(h, b.w->step_number());
        CHECK(b.until([&] { return !said.empty(); }));
        CHECK(nothing_loads(*b.w));
        CHECK_FALSE(b.w->payloads().has(h));
    }
    SUBCASE("to decode") {
        Reopened b(fill, milliseconds(1));
        Screened screen(b);
        screen.renderer.views().add(render::kImageView, [](std::span<const std::byte>, render::GpuData&, std::string&) -> bool { throw std::bad_alloc(); });
        render::RenderResult drawn;
        CHECK(b.until([&] {
            drawn = screen.draw();
            return !drawn.refused.empty();
        }));
        CHECK(drawn.refused[0].element == shown);
        CHECK(nothing_loads(*b.w));
    }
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

TEST_CASE("loading: what is asked for while dv.load is stopped comes once it is started again") {
    Id shown;
    Reopened b([&](World& w, Id root) { shown = image::create(w, kRedPng, sizeof(kRedPng), Placement{}, root); }, milliseconds(1));
    b.step();
    b.w->stop_system("dv.load");
    b.step();
    b.step();
    const Hash128 picture = b.w->get<image::Image>(shown)->encoded;
    b.w->payloads().fetch(picture, b.w->step_number());
    b.step();
    CHECK_FALSE(b.w->payloads().has(picture));
    REQUIRE(b.w->system("dv.load"));
    CHECK(b.until([&] { return b.w->payloads().has(picture); }));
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

TEST_CASE("loading: no frame waits for a shader to compile, two renderers wait for the same one, and one that goes meanwhile takes nothing with it") {
    const std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    board::Library lib(*w);
    const Id shown = w->create(lib.open());
    w->set(shown, Placement{});
    w->set(shown, RenderDescription{triangles(*w, 1)});

    PictureDevice device;
    device.compiling = kSlowRead;
    const render::DeviceHandle target = device.create_texture({64, 64, render::kWorkingFormat, render::kUseAttachment});
    render::Renderer stays(*w, device, lib.order());
    Longest frames;
    const auto drawn = [&](render::Renderer& r) {
        render::RenderResult out;
        frames.of([&] {
            w->step();
            out = r.render({{0, 0, 0}, 1, {64, 64}, 1}, target, 64, 64);
        });
        return out.drawn;
    };
    {
        render::Renderer goes(*w, device, lib.order());
        CHECK(drawn(goes) == 0);
        CHECK(drawn(stays) == 0);
        CHECK(drawn(goes) == 0);
    }
    const auto end = std::chrono::steady_clock::now() + kPatience;
    while (drawn(stays) == 0 && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(milliseconds(1));
    CHECK(drawn(stays) == 1);
    CHECK_MESSAGE(frames.ms < kLongStep, frames.ms << " ms");
    CHECK(device.compiled >= 1);
    CHECK_FALSE(w->has<RenderFailure>(shown));
}

TEST_CASE("loading: a shader is compiled while slow pictures, asked for before it, hold every thread that decodes") {
    // More than there are such threads.
    constexpr int kPictures = 8;
    const std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    board::Library lib(*w);
    const Id shown = w->create(lib.open());
    w->set(shown, Placement{});
    const auto held = std::make_shared<std::atomic<bool>>(true);
    int decoded = 0;
    for (int i = 1; i <= kPictures; ++i)
        w->payloads().loader->compute({uint64_t(i), uint64_t(i)}, shown, [held, &decoded]() -> Loader::Done {
            while (*held) std::this_thread::sleep_for(milliseconds(1));
            return {[&decoded](World&) { ++decoded; }, 0};
        });
    w->step();

    w->set(shown, RenderDescription{triangles(*w, 1)});
    PictureDevice device;
    const render::DeviceHandle target = device.create_texture({64, 64, render::kWorkingFormat, render::kUseAttachment});
    render::Renderer r(*w, device, lib.order());
    const auto drawn = [&] {
        w->step();
        return r.render({{0, 0, 0}, 1, {64, 64}, 1}, target, 64, 64).drawn;
    };
    // The pictures stay held, so only a shader that never comes gives up here.
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (drawn() == 0 && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(milliseconds(1));
    CHECK(drawn() == 1);
    CHECK(decoded == 0);
    *held = false;
    load_all(*w);
    CHECK(decoded == kPictures);
}

TEST_CASE("loading: closing waits for one job of each thread, however many are still asked for") {
    // More than any group has threads.
    constexpr uint64_t kJobs = 12;
    const std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    board::Library lib(*w);
    lib.open();
    std::atomic<bool> closing{false};
    std::array<std::atomic<int>, 3> began{};
    std::mutex m;
    std::map<std::thread::id, int> jobs;
    const auto work = [&](size_t group, milliseconds takes) {
        {
            const std::lock_guard<std::mutex> g(m);
            ++jobs[std::this_thread::get_id()];
        }
        ++began[group];
        while (!closing) std::this_thread::sleep_for(milliseconds(1));
        std::this_thread::sleep_for(takes);
    };
    // The reads take longest, so a group that is only asked to stop after them goes on meanwhile.
    w->payloads().backing = [&](Hash128, std::vector<std::byte>&) {
        work(0, 3 * kSlowRead);
        return false;
    };
    Loader& loader = *w->payloads().loader;
    for (uint64_t i = 1; i <= kJobs; ++i) {
        loader.read({i, 0}, {});
        loader.compute({i, 1}, {}, [&]() -> Loader::Done { return work(1, kSlowRead), Loader::Done{}; });
        loader.compile({i, 2}, {}, [&]() -> Loader::Done { return work(2, kSlowRead), Loader::Done{}; });
    }
    w->step();
    const auto all_began = [&] { return std::ranges::all_of(began, [](const std::atomic<int>& group) { return group > 0; }); };
    const auto end = std::chrono::steady_clock::now() + kPatience;
    while (!all_began() && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(milliseconds(1));
    CHECK(all_began());

    closing = true;
    Loader::remove(*w);
    for (const auto& [thread, done] : jobs) CHECK(done == 1);
}

TEST_CASE("loading: all the code that a description's shaders lack is asked for at once") {
    const std::unique_ptr<World> has_all = test_world(0, size_t(1) << 30), w = test_world(0, size_t(1) << 30);
    board::Library lib(*w);
    const Id shown = w->create(lib.open());
    w->set(shown, Placement{});
    w->set(shown, RenderDescription{triangles(*has_all, 2)});
    std::vector<Hash128> asked;
    w->payloads().ask_peers = [&](Hash128 h) {
        if (std::find(asked.begin(), asked.end(), h) == asked.end()) asked.push_back(h);
    };

    PictureDevice device(render::Code::Msl);
    const render::DeviceHandle target = device.create_texture({64, 64, render::kWorkingFormat, render::kUseAttachment});
    render::Renderer r(*w, device, lib.order());
    std::string rounds;
    do {
        for (const Hash128 h : std::exchange(asked, {})) {
            const PayloadBytes* sent = has_all->payloads().get(h);
            REQUIRE(sent);
            w->payloads().put(sent->data(), sent->size(), w->step_number());
        }
        w->step();
        r.render({{0, 0, 0}, 1, {64, 64}, 1}, target, 64, 64);
        rounds += std::to_string(asked.size()) + " ";
    } while (!asked.empty());
    // The description, its shaders, and the code of each stage.
    CHECK(rounds == "1 2 4 0 ");
    load_all(*w);
    CHECK(r.render({{0, 0, 0}, 1, {64, 64}, 1}, target, 64, 64).drawn == 1);
}
