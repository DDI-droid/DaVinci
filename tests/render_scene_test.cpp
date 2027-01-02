#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../core/src/render/lasso_lines.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/hud.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/lasso.hpp"
#include "davinci/lib/loader.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/text.hpp"
#include "davinci/lib/tree_sync.hpp"
#include "davinci/render/colour.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "davinci/render/renderer.hpp"
#include "draws_from.hpp"
#include "slow_files.hpp"
#include "test_world.hpp"

using namespace dv;
using namespace dv::render;

namespace {

constexpr int kLineSamples = 40;
constexpr float kSampleMs = 8;

std::vector<char> inter() {
    std::ifstream f(std::string(DV_ASSETS_DIR) + "/fonts/InterVariable.ttf", std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

std::vector<ink::Sample> line(Vec2 a, Vec2 b) {
    std::vector<ink::Sample> out;
    for (int i = 0; i <= kLineSamples; ++i) {
        float t = float(i) / kLineSamples;
        ink::Sample s;
        s.x = a.x + (b.x - a.x) * t;
        s.y = a.y + (b.y - a.y) * t;
        s.t = float(i) * kSampleMs;
        out.push_back(s);
    }
    return out;
}

ink::Brush red_brush() {
    ink::Brush b;
    b.thinning = 0;
    b.color = {1, 0, 0, 1};
    return b;
}

// A board with a library, and a scene with the library's kinds.
struct Fixture {
    std::unique_ptr<World> w = test_world(0, size_t(1) << 30);
    board::Library lib{*w};
    std::unique_ptr<GpuScene> scene;
    Hash128 font;
    Fixture() {
        lib.open();
        std::vector<char> bytes = inter();
        font = text::add_font(*w, bytes.data(), bytes.size());
    }
    GpuScene& start() {
        w->step();
        scene = std::make_unique<GpuScene>(*w, lib.order());
        add_ready_made_makers(*scene);
        scene->update(~0u);
        return *scene;
    }
    Id stroke(float y) { return ink::create(*w, line({0, y}, {40, y}), red_brush()); }
    Id image(uint32_t width, uint32_t height) {
        Id id = w->create(Id{});
        w->set(id, Placement{});
        w->set(id, image::Image{Hash128{3, 4}, width, height, 4, 0});
        return id;
    }
    Id described() {
        Id id = w->create(Id{});
        w->set(id, Placement{});
        w->set(id, RenderDescription{Hash128{5, 6}});
        return id;
    }
};

Id element_of(const GpuScene& s, uint32_t item) {
    const ElementData& e = s.elements()[s.items()[item].element];
    return Id(uint64_t(e.id[0]) | uint64_t(e.id[1]) << 32);
}

// The element whose item is at a draw-order position, from its record.
Id element_at(const GpuScene& s, size_t position) { return element_of(s, s.order()[position]); }

// The elements whose items were written since the last call.
std::vector<Id> items_written(GpuScene& s) {
    std::vector<Id> out;
    for (auto [first, end] : s.take_items_written())
        for (uint32_t i = first; i < end; ++i) out.push_back(element_of(s, i));
    return out;
}

// The elements whose records were written since the last call.
std::vector<Id> records_written(GpuScene& s) {
    std::vector<Id> out;
    for (auto [first, end] : s.take_elements_written())
        for (uint32_t slot = first; slot < end; ++slot) {
            const ElementData& e = s.elements()[slot];
            out.push_back(Id(uint64_t(e.id[0]) | uint64_t(e.id[1]) << 32));
        }
    return out;
}

struct AllocationDevice : Device {
    using At = std::vector<std::byte>::difference_type;
    DeviceHandle next_handle = 1;
    // What the scene's buffers were given by the CPU and by the GPU since this was last set to 0.
    uint64_t written = 0, copied = 0;
    // The same of what the CPU gave, by the first buffer of each line.
    std::unordered_map<DeviceHandle, uint64_t> written_to;
    // The first of the buffers that took over one from the other, by each of the later ones.
    std::unordered_map<DeviceHandle, DeviceHandle> first_of;
    // All that was ever written to such a line of buffers, as if the first had been large enough.
    std::unordered_map<DeviceHandle, std::vector<std::byte>> line;
    std::unordered_set<DeviceHandle> uploads;
    uint32_t fail_next_buffer_allocations = 0;
    bool invalid_buffer_write = false;
    // What the draws have bound last, by the name it has there.
    std::unordered_map<std::string, DeviceHandle> drawn_from;
    std::vector<DeviceHandle> created_buffers;
    std::vector<uint64_t> failed_buffer_sizes;
    std::unordered_map<DeviceHandle, std::vector<std::byte>> buffers;

    uint32_t features() const override { return kAllFeatures; }
    Limits limits() const override {
        Limits out;
        out.texture_size = 16384;
        out.buffer_bytes = uint64_t(1) << 30;
        out.uniform_range = uint64_t(1) << 30;
        out.storage_range = uint64_t(1) << 30;
        out.dispatch[0] = out.dispatch[1] = out.dispatch[2] = 65535;
        return out;
    }
    Code code() const override { return Code::Spirv; }
    bool clip_y_down() const override { return true; }
    uint64_t binding_alignment() const override { return 16; }
    DeviceHandle create_buffer(const BufferInfo& info) override {
        if (fail_next_buffer_allocations) {
            --fail_next_buffer_allocations;
            failed_buffer_sizes.push_back(info.bytes);
            return kNoHandle;
        }
        DeviceHandle handle = next_handle++;
        buffers.emplace(handle, std::vector<std::byte>(size_t(info.bytes)));
        created_buffers.push_back(handle);
        first_of[handle] = handle;
        if (info.usage & kUseUpload) uploads.insert(handle);
        return handle;
    }
    DeviceHandle create_texture(const TextureInfo&) override { return next_handle++; }
    DeviceHandle create_sampler(const SamplerInfo&) override { return next_handle++; }
    std::function<DeviceHandle()> compile_pipeline(const PipelineInfo&, std::string*) override {
        return [this] { return next_handle++; };
    }
    void destroy(DeviceHandle handle) override { buffers.erase(handle); }
    void write_buffer(DeviceHandle handle, uint64_t offset, std::span<const std::byte> bytes) override {
        auto it = buffers.find(handle);
        if (it == buffers.end() || offset > it->second.size() || bytes.size() > it->second.size() - size_t(offset)) {
            invalid_buffer_write = true;
            return;
        }
        std::copy(bytes.begin(), bytes.end(), it->second.begin() + At(offset));
        if (uploads.contains(handle)) return;
        written += bytes.size();
        written_to[first_of.at(handle)] += bytes.size();
        std::vector<std::byte>& all = line[first_of.at(handle)];
        all.resize(std::max(all.size(), size_t(offset) + bytes.size()));
        std::copy(bytes.begin(), bytes.end(), all.begin() + At(offset));
    }
    void copy_buffer(DeviceHandle from, DeviceHandle to, uint64_t offset, uint64_t bytes) override {
        const std::vector<std::byte>& source = buffers.at(from);
        REQUIRE(offset + bytes <= std::min(source.size(), buffers.at(to).size()));
        std::copy_n(source.begin() + At(offset), bytes, buffers.at(to).begin() + At(offset));
        first_of[to] = first_of.at(from);
        copied += bytes;
    }
    // What the last of the buffers that began with this one holds.
    const std::vector<std::byte>& newest(DeviceHandle first) const {
        const auto last = std::find_if(created_buffers.rbegin(), created_buffers.rend(), [&](DeviceHandle h) { return first_of.at(h) == first && buffers.contains(h); });
        REQUIRE(last != created_buffers.rend());
        return buffers.at(*last);
    }
    void zero_buffer(DeviceHandle handle) override {
        auto it = buffers.find(handle);
        if (it != buffers.end()) std::fill(it->second.begin(), it->second.end(), std::byte{});
    }
    void write_rows(DeviceHandle, uint32_t, std::span<const std::byte>) override {}
    void begin_render_pass(const RenderPassInfo&) override {}
    void end_render_pass() override {}
    void execute(const Call& call) override {
        for (const Binding& b : call.bindings) drawn_from[b.param->name] = b.resource;
    }
    bool submit(std::string*) override { return true; }
    bool read_texture(DeviceHandle, std::vector<std::byte>&) override { return false; }
    bool read_buffer(DeviceHandle handle, uint64_t offset, uint64_t size, std::vector<std::byte>& out) override {
        auto it = buffers.find(handle);
        if (it == buffers.end() || offset > it->second.size() || size > it->second.size() - size_t(offset)) return false;
        auto first = it->second.begin() + std::vector<std::byte>::difference_type(offset);
        out.assign(first, first + std::vector<std::byte>::difference_type(size));
        return true;
    }
};

// The entities a part of the scene's order draws, one after the other; free places draw nothing.
std::vector<Id> entities_in(const GpuScene& s, size_t begin, size_t end) {
    std::vector<Id> out;
    for (size_t at = begin; at < end; ++at)
        if (const Id id = element_at(s, at); id && (out.empty() || out.back() != id)) out.push_back(id);
    return out;
}

// What one draw covers: an image, or a run of other entities.
struct Run {
    std::vector<Id> entities;
    Id image;
    bool operator==(const Run&) const = default;
};

// The runs a sort of all the entities and a walk over them give, cut around each image and at each of the others.
std::vector<Run> sorted_anew(World& w, const order::Index& index, std::vector<Id> ids, std::span<const DrawKey> others) {
    const auto key = [&](Id id) { return draw_key(*w.get<WorldPlacement>(id), id, index); };
    std::sort(ids.begin(), ids.end(), [&](Id a, Id b) { return drawn_before(key(a), key(b)); });
    std::vector<Run> out;
    bool open = false;
    size_t next = 0;
    for (Id id : ids) {
        for (; next < others.size() && drawn_before(others[next], key(id)); ++next) open = false;
        const bool image = w.has<image::Image>(id);
        if (image || !open) out.push_back({{}, image ? id : Id{}});
        out.back().entities.push_back(id);
        open = !image;
    }
    return out;
}

// What the main node does, as it comes here.
template <class F> void by_the_main_node(World& w, F&& run) {
    const Author own = w.author(), main_node{kNodeDevice, sync::kSyncAgent};
    w.collect(own);
    w.set_author(main_node);
    run();
    w.collect(main_node);
    w.set_author(own);
}

// Has the loader's threads finish what the last frame gave them.
void all_encoded(World& w) {
    Loader& loader = *w.payloads().loader;
    for (loader.step(); !loader.idle(); loader.step()) std::this_thread::sleep_for(std::chrono::microseconds(200));
}

// More strokes in a row than one frame has time for, and an iPad's display at the far end of the row.
constexpr int kRow = 4000;
constexpr double kApart = 100;

struct Display {
    Fixture& b;
    AllocationDevice device;
    DeviceHandle target = device.create_texture({64, 64, kWorkingFormat, kUseAttachment});
    Renderer renderer{*b.w, device, b.lib.order()};
    std::vector<Id> row;
    int frames = 0;

    explicit Display(Fixture& board) : b(board) {
        Description scene;
        scene.scope = Scope::Instances;
        scene.query = renderer.scene().kinds();
        renderer.set_scene(put(*b.w, scene));
    }
    void row_arrives() {
        by_the_main_node(*b.w, [&] {
            for (int i = 0; i < kRow; ++i) {
                Placement at;
                at.pos = {i * kApart, 0, 0};
                row.push_back(ink::create(*b.w, line({0, 0}, {40, 0}), red_brush(), {}, at));
            }
        });
    }
    // A step and the display's next frame.
    RenderResult frame() {
        b.w->step();
        RenderOptions options;
        options.shown_at = double(++frames) / 120;
        return renderer.render({{kRow * kApart, 0, 0}, 1, {64, 64}, 1}, target, 64, 64, options);
    }
    // The record an entity's items are drawn with; none has them all 0.
    ElementData record(Id id) {
        const GpuScene& s = renderer.scene();
        for (uint32_t item : s.order())
            if (element_of(s, item) == id) return s.elements()[s.items()[item].element];
        return {};
    }
    // The colour each entity is drawn in.
    std::unordered_map<uint64_t, Vec4> drawn() {
        std::unordered_map<uint64_t, Vec4> out;
        const GpuScene& s = renderer.scene();
        for (uint32_t item : s.order())
            if (const Id id = element_of(s, item)) out[id.v] = s.items()[item].color;
        return out;
    }
};

// The first buffer that held what the scene is drawn from under this name, once something is drawn.
DeviceHandle scene_buffer(Display& d, const std::string& name) {
    Description scene = draws_from(*d.b.w, Scope::Instances,
        {from_world("items", Kind::Buffer, {Source::Instances}), from_world("records", Kind::Buffer, {Source::Elements}), from_world("order", Kind::Buffer, {Source::Order}),
         from_world("atlas", Kind::Buffer, {Source::Atlas})});
    scene.query = d.renderer.scene().kinds();
    REQUIRE(validate(scene) == "");
    d.renderer.set_scene(put(*d.b.w, scene));
    while (d.device.drawn_from.empty() && d.frames < 1000) {
        d.frame();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(d.device.drawn_from.size() == 4);
    return d.device.first_of.at(d.device.drawn_from.at(name));
}

// Whether the frames in which a row came to be so run from its end to its start, but for the few that are as near and one in each frame that has waited longest.
bool nearest_first(const std::vector<int>& frame_of) {
    constexpr size_t kAsNear = 30;
    int early = 0;
    for (size_t i = kAsNear; i < frame_of.size(); ++i) early += frame_of[i] > frame_of[i - kAsNear];
    return early <= *std::max_element(frame_of.begin(), frame_of.end());
}

} // namespace

TEST_CASE("render scene: strokes and text become items in draw order, each element's items together") {
    Fixture b;
    Id first = b.stroke(0);
    Id word = text::create(*b.w, "Hi", b.font);
    Id last = b.stroke(10);
    GpuScene& s = b.start();
    REQUIRE(s.size() == 3);
    REQUIRE(s.order().size() == 4);
    CHECK(element_at(s, 0) == first);
    CHECK(element_at(s, 1) == word);
    CHECK(element_at(s, 2) == word);
    CHECK(element_at(s, 3) == last);
    for (uint32_t i : s.order()) {
        const Item& item = s.items()[i];
        CHECK(item.kind == uint32_t(ItemKind::Outline));
        CHECK(item.rect.z > item.rect.x);
        CHECK(item.rect.w > item.rect.y);
    }
    const Item& stroke = s.items()[s.order()[0]];
    CHECK(stroke.color.x > 0.8f);
    CHECK(stroke.color.w == 1);
    CHECK(s.atlas().end() > 0);
}

TEST_CASE("render scene: view descendants use screen records and remain above the board") {
    Fixture b;
    World& w = *b.w;
    Id view = w.create();
    Id other = w.create();
    w.set(view, ViewState{});
    w.set(other, ViewState{});
    Id board = b.stroke(0);
    Id hud = b.stroke(1);
    Id foreign = b.stroke(2);
    w.set_parent(hud, view);
    w.set_parent(foreign, other);
    Placement board_at = *w.get<Placement>(board);
    board_at.layer = std::numeric_limits<int32_t>::max();
    w.set(board, board_at);
    Placement hud_at = *w.get<Placement>(hud);
    hud_at.pos = {11, 23, 0};
    hud_at.layer = std::numeric_limits<int32_t>::min();
    w.set(hud, hud_at);
    w.step();
    GpuScene& s = b.start();
    s.select_view(view);
    s.update(~0u);
    REQUIRE(s.size() == 2);
    CHECK(element_at(s, 0) == board);
    CHECK(element_at(s, s.order().size() - 1) == hud);
    const ElementData& record = s.elements()[s.items()[s.order().back()].element];
    CHECK(record.id[2] == 1);
    CHECK(record.pos_hi.x == doctest::Approx(11));
    CHECK(record.pos_hi.y == doctest::Approx(23));
    s.take_items_written();
    s.take_elements_written();
    ViewState moved;
    moved.camera = {9007199254740992.0, -9007199254740992.0, 0};
    moved.zoom = 0.01f;
    w.set(view, moved);
    w.step();
    s.update(~0u);
    const auto pinched_items = items_written(s);
    const auto pinched_records = records_written(s);
    CHECK(std::find(pinched_items.begin(), pinched_items.end(), hud) == pinched_items.end());
    CHECK(std::find(pinched_records.begin(), pinched_records.end(), hud) == pinched_records.end());
    board_at.pos.x = 100;
    w.set(board, board_at);
    w.step();
    s.update(~0u);
    const auto changed_items = items_written(s);
    const auto changed_records = records_written(s);
    CHECK(std::find(changed_items.begin(), changed_items.end(), hud) == changed_items.end());
    CHECK(std::find(changed_records.begin(), changed_records.end(), hud) == changed_records.end());
    s.select_view(other);
    s.update(~0u);
    REQUIRE(s.size() == 2);
    CHECK(element_at(s, s.order().size() - 1) == foreign);
}

TEST_CASE("render scene: a HUD shape uses an encoded outline and follows its view") {
    Fixture b;
    World& w = *b.w;
    Id view = w.create();
    w.set(view, ViewState{});
    Id shape = w.create(view);
    w.set(shape, Placement{});
    w.set(shape, hud::Shape{{90, 40}, 12, {0.2f, 0.4f, 0.8f, 1}});
    GpuScene& s = b.start();
    s.select_view(view);
    for (int i = 0; i < 3000 && s.order().empty(); ++i) {
        w.step();
        s.update(~0u);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(s.order().size() == 1);
    CHECK(element_at(s, 0) == shape);
    CHECK(s.elements()[s.items()[s.order()[0]].element].id[2] == 1);
    const Bounds* bounds = w.get<Bounds>(shape);
    REQUIRE(bounds);
    CHECK(bounds->max.x == doctest::Approx(90));
    CHECK(bounds->max.y == doctest::Approx(40));
}

TEST_CASE("render scene: an agent can add and remove a view child") {
    Fixture b;
    World& w = *b.w;
    Id view = w.create();
    w.set(view, ViewState{});
    GpuScene& s = b.start();
    s.select_view(view);
    s.update(~0u);
    Id added = b.stroke(5);
    w.set_parent(added, view);
    w.step();
    s.update(~0u);
    REQUIRE(s.size() == 1);
    CHECK(element_at(s, 0) == added);
    w.destroy(added);
    w.step();
    s.update(~0u);
    CHECK(s.size() == 0);
}

TEST_CASE("render scene: a layer above draws after, whatever the tree order") {
    Fixture b;
    Id raised = b.stroke(0);
    Placement p = *b.w->get<Placement>(raised);
    p.layer = 1;
    b.w->set(raised, p);
    Id plain = b.stroke(10);
    GpuScene& s = b.start();
    REQUIRE(s.order().size() == 2);
    CHECK(element_at(s, 0) == plain);
    CHECK(element_at(s, 1) == raised);
}

TEST_CASE("render scene: segments break around elements drawn by their own descriptions, and around each image") {
    Fixture b;
    Id first = b.stroke(0);
    b.stroke(5);
    Id between = b.described();
    Id after = b.stroke(10);
    Id picture = b.image(2, 2);
    Id last = b.stroke(15);
    GpuScene& s = b.start();
    REQUIRE(s.size() == 5);
    const WorldPlacement* at = b.w->get<WorldPlacement>(between);
    REQUIRE(at);
    DrawKey others[] = {draw_key(*at, between, b.lib.order())};
    std::vector<Segment> segs = s.segments(others);
    REQUIRE(segs.size() == 4);
    CHECK(segs[0].begin == 0);
    CHECK(segs[0].end == 2);
    CHECK(segs[0].first.id == first);
    CHECK(segs[1].begin == 2);
    CHECK(segs[1].end == 3);
    CHECK(segs[1].first.id == after);
    CHECK(segs[2].image == picture);
    CHECK(segs[2].end - segs[2].begin == 1);
    CHECK(s.items()[s.order()[segs[2].begin]].kind == uint32_t(ItemKind::Image));
    CHECK(segs[3].first.id == last);
    CHECK(segs[3].end == s.order().size());
    CHECK(s.segments({}).size() == 3);
}

TEST_CASE("render scene: moving an element rewrites only its record, in the step it moves; deleting it frees its items") {
    Fixture b;
    Id moved = b.stroke(0);
    Id word = text::create(*b.w, "Hi", b.font);
    GpuScene& s = b.start();
    items_written(s);
    records_written(s);
    Placement p = *b.w->get<Placement>(moved);
    p.pos.x += 5;
    b.w->set(moved, p);
    b.w->step();
    s.update(~0u);
    std::vector<Id> items = items_written(s), records = records_written(s);
    CHECK(std::find(items.begin(), items.end(), moved) == items.end());
    CHECK(std::find(records.begin(), records.end(), moved) != records.end());
    b.w->destroy(word);
    b.w->step();
    s.update(~0u);
    CHECK(s.size() == 1);
    CHECK(s.order().size() == 1);
    CHECK(element_at(s, 0) == moved);
}

TEST_CASE("render scene: the lasso's lines come after everything, are written only when they change, and go with the selection") {
    Fixture f;
    f.w->system("dv.selection", [](World&) {});
    const Id view = f.w->create(Id{});
    f.w->set(view, ViewState{});
    f.stroke(0);
    const Id selected = f.stroke(50);
    GpuScene& s = f.start();
    const auto draw = [&] {
        f.w->step();
        s.update(~0u);
        draw_lasso(*f.w, s, 1);
    };
    draw();
    REQUIRE(s.order().size() == 2);
    CHECK(s.segments({}).size() == 1);
    f.w->set(selected, input::Selected{view});
    draw();
    REQUIRE(s.order().size() == 6);
    std::vector<Segment> runs = s.segments({});
    REQUIRE(runs.size() == 2);
    CHECK(runs[0].end == 2);
    CHECK(runs[1].begin == 2);
    CHECK(runs[1].end == 6);
    s.take_order_written();
    s.take_items_written();
    s.take_elements_written();
    draw();
    CHECK(s.take_order_written().empty());
    CHECK(s.take_items_written().empty());
    CHECK(s.take_elements_written().empty());
    const Id later = f.stroke(100);
    draw();
    REQUIRE(s.order().size() == 7);
    CHECK(element_at(s, 2) == later);
    CHECK(element_at(s, 6) == Id{});
    f.w->remove<input::Selected>(selected);
    draw();
    CHECK(s.order().size() == 3);
    CHECK(s.segments({}).size() == 1);
    // The line is there while the Pencil draws it and gone once it lifts, whatever becomes of the loop.
    input::LassoLoop loop;
    loop.count = 2;
    loop.points[1] = {100, 0};
    f.w->set(view, loop);
    draw();
    CHECK(s.order().size() > 3);
    f.w->write<input::LassoLoop>(view)->closed = 1;
    draw();
    CHECK(s.order().size() == 3);
}

TEST_CASE("render scene: the lasso's tool says how its loop and its frame look, whichever tool is in use, and the frame goes with dv.selection") {
    Fixture f;
    f.w->system("dv.selection", [](World&) {});
    const Id view = f.w->create(Id{}), tool = f.w->create(view), selected = f.stroke(0);
    f.w->set(view, ViewState{});
    f.w->set(tool, input::Lasso{});
    f.w->set(selected, input::Selected{view});
    GpuScene& s = f.start();
    // What is drawn over the stroke.
    const auto drawn = [&] {
        f.w->step();
        s.update(~0u);
        draw_lasso(*f.w, s, 1);
        std::vector<Item> lines;
        for (size_t i = 1; i < s.order().size(); ++i) lines.push_back(s.items()[s.order()[i]]);
        return lines;
    };
    const auto all_in = [](const std::vector<Item>& lines, Vec4 colour) {
        const Vec4 c = working_colour(colour);
        return std::all_of(lines.begin(), lines.end(), [&](const Item& i) { return i.color.x == c.x && i.color.y == c.y && i.color.z == c.z && i.color.w == c.w; });
    };
    const Vec4 green{0, 0.6f, 0.2f, 1};
    std::vector<Item> lines = drawn();
    REQUIRE(lines.size() == 4);
    CHECK(all_in(lines, input::Lasso{}.color));
    f.w->write<input::Lasso>(tool)->color = green;
    lines = drawn();
    REQUIRE(lines.size() == 4);
    CHECK(all_in(lines, green));
    f.w->stop_system("dv.selection");
    CHECK(drawn().empty());

    input::LassoLoop loop;
    loop.count = 2;
    loop.points[1] = {100, 0};
    f.w->set(view, loop);
    lines = drawn();
    CHECK(lines.size() == 10);
    CHECK(all_in(lines, green));
    f.w->write<input::Lasso>(tool)->dash = 16;
    CHECK(drawn().size() == 5);
    // Dashes of nothing count as one point long, so the line has an end.
    f.w->write<input::Lasso>(tool)->dash = 0;
    f.w->write<input::Lasso>(tool)->gap = 0;
    CHECK(drawn().size() == 100);
    f.w->write<input::Lasso>(tool)->thickness = 0;
    CHECK(drawn().empty());
}

TEST_CASE("renderer: a display's frame makes what came only until its time is up, the nearest to its view first") {
    Fixture b;
    std::unique_ptr<Display> d;
    SUBCASE("while it is shown") {
        d = std::make_unique<Display>(b);
        d->frame();
        d->row_arrives();
    }
    SUBCASE("before it is shown first") {
        Display before(b);
        before.row_arrives();
        b.w->step();
        d = std::make_unique<Display>(b);
        d->row = before.row;
    }
    std::vector<int> frame_of(d->row.size());
    size_t shown = 0;
    while (shown < d->row.size() && d->frames < kRow) {
        d->frame();
        const auto drawn = d->drawn();
        CHECK(drawn.size() > shown);
        shown = drawn.size();
        for (size_t i = 0; i < d->row.size(); ++i)
            if (!frame_of[i] && drawn.contains(d->row[i].v)) frame_of[i] = d->frames;
    }
    CHECK(shown == d->row.size());
    CHECK(d->frames > 3);
    CHECK(nearest_first(frame_of));
}

TEST_CASE("renderer: what is drawn, changed or moved here is in the very next frame, however much waits") {
    Fixture b;
    Display d(b);
    d.frame();
    d.row_arrives();
    const Id drawn_here = b.stroke(20);
    d.frame();
    CHECK(d.drawn().contains(drawn_here.v));
    CHECK(d.drawn().size() < d.row.size());

    const Id farthest = d.row[0], moved = d.row.back();
    b.w->write<ink::Stroke>(farthest)->brush.color = {0, 1, 0, 1};
    Placement at = *b.w->get<Placement>(moved);
    at.pos.y = 7;
    b.w->set(moved, at);
    d.frame();
    const auto drawn = d.drawn();
    REQUIRE(drawn.contains(farthest.v));
    CHECK(drawn.at(farthest.v).y > 0.5f);
    CHECK(d.record(moved).pos_hi.y == 7);
    CHECK(d.record(farthest).pos_hi.y == 0);
    CHECK(drawn.size() < d.row.size());

    b.w->destroy(d.row[1]);
    by_the_main_node(*b.w, [&] { b.w->destroy(moved); });
    d.frame();
    CHECK_FALSE(d.drawn().contains(moved.v));
    const size_t left = d.row.size() + 1 - 2;
    while (d.drawn().size() < left && d.frames < kRow) d.frame();
    d.frame();
    CHECK(d.drawn().size() == left);
}

TEST_CASE("renderer: what is shown keeps its look until a frame has time for the new one") {
    Fixture b;
    Display d(b);
    d.row_arrives();
    b.w->step();
    d.renderer.scene().update(~0u);
    REQUIRE(d.drawn().size() == d.row.size());
    by_the_main_node(*b.w, [&] {
        for (Id id : d.row) b.w->write<ink::Stroke>(id)->brush.color = {0, 1, 0, 1};
    });
    std::vector<int> frame_of(d.row.size());
    size_t changed = 0;
    while (changed < d.row.size() && d.frames < kRow) {
        d.frame();
        const auto drawn = d.drawn();
        CHECK(drawn.size() == d.row.size());
        for (size_t i = 0; i < d.row.size(); ++i)
            if (!frame_of[i] && drawn.at(d.row[i].v).y > 0.5f) {
                frame_of[i] = d.frames;
                ++changed;
            }
    }
    CHECK(changed == d.row.size());
    CHECK(d.frames > 1);
    CHECK(nearest_first(frame_of));
}

TEST_CASE("render scene: with time for one thing in each frame, what waited longest is made, also beside one that changes in every step") {
    Fixture b;
    GpuScene& s = b.start();
    const auto stroke_at = [&](double x) {
        Placement at;
        at.pos = {x, 0, 0};
        return ink::create(*b.w, line({0, 0}, {40, 0}), red_brush(), {}, at);
    };
    Id far, older, busy;
    by_the_main_node(*b.w, [&] {
        far = stroke_at(50000);
        older = stroke_at(10);
        busy = stroke_at(20);
    });
    std::set<uint64_t> drawn;
    for (int frame = 0; frame < 6; ++frame) {
        by_the_main_node(*b.w, [&] { b.w->write<ink::Stroke>(busy)->brush.color = {0, float(frame) / 8, 0, 1}; });
        b.w->step();
        s.update(~0u, {std::chrono::steady_clock::time_point::min(), {}});
        for (uint32_t item : s.order()) drawn.insert(element_of(s, item).v);
    }
    CHECK(drawn.contains(busy.v));
    CHECK(drawn.contains(older.v));
    CHECK(drawn.contains(far.v));
}

TEST_CASE("render scene: one that comes far away has its turn after those that waited before it, however often they change") {
    constexpr int kBusy = 200;
    Fixture b;
    std::vector<Id> busy;
    for (int i = 0; i < kBusy; ++i) busy.push_back(b.stroke(float(i)));
    GpuScene& s = b.start();
    Id far;
    const auto frame = [&](int number) {
        by_the_main_node(*b.w, [&] {
            for (Id id : busy) b.w->write<ink::Stroke>(id)->brush.color = {0, float(number % 100) / 100, 0, 1};
        });
        b.w->step();
        // Time for a few of them.
        s.update(~0u, {std::chrono::steady_clock::now() + std::chrono::microseconds(300), {}});
    };
    for (int i = 0; i < 600; ++i) frame(i);
    by_the_main_node(*b.w, [&] {
        Placement at;
        at.pos = {50000, 0, 0};
        far = ink::create(*b.w, line({0, 0}, {40, 0}), red_brush(), {}, at);
    });
    int waited = 0;
    for (bool shown = false; !shown && waited < 600; ++waited) {
        frame(waited);
        const std::vector<uint32_t>& order = s.order();
        shown = std::any_of(order.begin(), order.end(), [&](uint32_t item) { return element_of(s, item) == far; });
    }
    MESSAGE("shown after " << waited << " frames");
    CHECK(waited <= kBusy + 1);
}

TEST_CASE("render scene: those whose picture is there now are made before what else waits, and in the frame's time too") {
    Fixture b;
    std::vector<Id> ready;
    for (int i = 0; i < 5; ++i) ready.push_back(b.stroke(float(10 * i)));
    const Id waits = b.stroke(100);
    GpuScene& s = b.start();
    items_written(s);
    by_the_main_node(*b.w, [&] { b.w->write<ink::Stroke>(waits)->brush.color = {0, 1, 0, 1}; });
    b.w->step();
    for (Id id : ready) s.make_next(id);
    std::vector<size_t> made;
    std::set<uint64_t> all;
    for (size_t frame = 0; frame < ready.size(); ++frame) {
        s.update(~0u, {std::chrono::steady_clock::time_point::min(), {}});
        const std::vector<Id> written = items_written(s);
        made.push_back(written.size());
        for (Id id : written) all.insert(id.v);
    }
    // Time for one thing in each, and beside it the one that has waited longest.
    CHECK(made == std::vector<size_t>{2, 1, 1, 1, 1});
    CHECK(all.size() == ready.size() + 1);
}

TEST_CASE("render scene: those whose picture is there now are made in the order in which they were told") {
    Fixture b;
    const Id first = b.stroke(0), second = b.stroke(10);
    GpuScene& s = b.start();
    items_written(s);
    s.make_next(second);
    s.make_next(first);
    for (Id told : {second, first}) {
        s.update(~0u, {std::chrono::steady_clock::time_point::min(), {}});
        CHECK(items_written(s) == std::vector<Id>{told});
    }
}

TEST_CASE("render scene: one from elsewhere that takes another's place near the view is made in its frame, although thousands were told and hundreds are left over") {
    constexpr int kShown = 2000, kTimesTold = 200, kLeftOver = 500;
    Fixture b;
    std::vector<Id> shown;
    for (int i = 0; i < kShown; ++i) shown.push_back(b.stroke(float(i % 100)));
    const auto stroke_at = [&b](double x, float length) {
        Placement at;
        at.pos.x = x;
        return ink::create(*b.w, line({0, 0}, {length, 0}), red_brush(), {}, at);
    };
    Id close = stroke_at(0, 30);
    GpuScene& s = b.start();
    const auto drawn = [&s](Id id) { return std::ranges::count(entities_in(s, 0, s.order().size()), id) == 1; };
    std::vector<Id> left_over;
    by_the_main_node(*b.w, [&] {
        for (int i = 0; i < kLeftOver; ++i) left_over.push_back(stroke_at(100, float(50 + i)));
    });
    b.w->step();
    s.update(~0u, {std::chrono::steady_clock::time_point::min(), {}});
    REQUIRE(std::ranges::count_if(left_over, drawn) == 1);
    for (int i = 0; i < kTimesTold; ++i)
        for (Id id : shown) s.make_next(id);
    by_the_main_node(*b.w, [&] {
        b.w->destroy(close);
        close = stroke_at(0, 31);
    });
    b.w->step();
    s.update(~0u, {std::chrono::steady_clock::now() + std::chrono::milliseconds(100), {}});
    CHECK(drawn(close));
    // Beside the oldest none is encoded for later, while so many wait for their place already.
    CHECK(std::ranges::count_if(left_over, [&](Id id) { return s.waits(id); }) <= 1);
}

TEST_CASE("renderer: strokes from elsewhere that take the place of others are there in the very frame in which those go") {
    Fixture b;
    Display d(b);
    float length = 40;
    Id there;
    const auto replaced = [&] {
        by_the_main_node(*b.w, [&] {
            if (there) b.w->destroy(there);
            there = ink::create(*b.w, line({0, 0}, {++length, 0}), red_brush());
        });
    };
    replaced();
    while (d.drawn().empty() && d.frames < 100) {
        d.frame();
        all_encoded(*b.w);
    }
    REQUIRE(d.drawn().size() == 1);
    SUBCASE("once") {
        replaced();
        for (int i = 0; i < 10; ++i) {
            d.frame();
            CHECK(d.drawn().size() == 1);
        }
    }
    SUBCASE("in every step") {
        for (int i = 0; i < 30; ++i) {
            replaced();
            d.frame();
            CHECK(d.drawn().size() == 1);
            CHECK(d.drawn().contains(there.v));
        }
    }
    SUBCASE("when a part in the middle is erased") {
        by_the_main_node(*b.w, [&] { REQUIRE(ink::cut(*b.w, there, {20, -50}, {20, 50}, 2)); });
        d.frame();
        CHECK(d.drawn().size() == 2);
    }
}

TEST_CASE("renderer: what a frame has no time for is encoded beside those after it, and what is drawn here is in the very next one") {
    constexpr size_t kArrive = 2000;
    Fixture b;
    Display d(b);
    d.frame();
    b.w->stop_system("dv.load");
    b.w->step();
    b.w->step();
    by_the_main_node(*b.w, [&] {
        for (size_t i = 0; i < kArrive; ++i) b.stroke(float(i));
    });
    d.frame();
    const size_t in_time = d.drawn().size();
    CHECK(in_time > 0);
    CHECK(in_time < kArrive);
    const Id drawn_here = b.stroke(-50);
    for (int i = 0; i < 5; ++i) {
        d.frame();
        const auto drawn = d.drawn();
        CHECK(drawn.size() == in_time + 1);
        CHECK(drawn.contains(drawn_here.v));
    }
    {
        // A scene that goes meanwhile takes nothing with it.
        Display goes(b);
        goes.frame();
    }
    REQUIRE(b.w->system("dv.load"));
    while (d.drawn().size() <= kArrive && d.frames < 5000) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        d.frame();
    }
    CHECK(d.drawn().size() == kArrive + 1);
}

TEST_CASE("renderer: outlines that come from elsewhere wait for no picture that is being decoded, and for no shader that is being compiled") {
    // More than there are threads for either.
    constexpr int kOfEach = 8;
    constexpr size_t kArrive = 2000;
    Fixture b;
    Display d(b);
    d.frame();
    const auto held = std::make_shared<std::atomic<bool>>(true);
    const auto takes_long = [held]() -> Loader::Done {
        while (*held) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return {[](World&) {}, 0};
    };
    for (uint64_t i = 1; i <= kOfEach; ++i) {
        b.w->payloads().loader->compute({i, i}, {}, takes_long);
        b.w->payloads().loader->compile({i, i}, {}, takes_long);
    }
    b.w->step();
    by_the_main_node(*b.w, [&] {
        for (size_t i = 0; i < kArrive; ++i) b.stroke(float(i));
    });
    while (d.drawn().size() < kArrive && d.frames < 2000) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        d.frame();
    }
    CHECK(d.drawn().size() == kArrive);
    *held = false;
}

TEST_CASE("renderer: a stroke that another machine changes in every step is shown at once, and always as it is by then") {
    constexpr int kChanges = 30;
    Fixture b;
    Display d(b);
    d.frame();
    std::vector<Id> looks;
    for (int i = 0; i < kChanges; ++i) looks.push_back(ink::create(*b.w, line({0, 0}, {40.f + float(i), 0}), red_brush()));
    Id changes;
    by_the_main_node(*b.w, [&] { changes = b.stroke(0); });
    d.frame();
    const auto rect = [&](Id id) {
        const GpuScene& s = d.renderer.scene();
        for (uint32_t item : s.order())
            if (element_of(s, item) == id) return s.items()[item].rect;
        return Vec4{};
    };
    for (Id look : looks) {
        by_the_main_node(*b.w, [&] { b.w->set(changes, *b.w->get<ink::Stroke>(look)); });
        d.frame();
        REQUIRE(rect(look).z > 0);
        CHECK(rect(changes).z == rect(look).z);
    }
}

TEST_CASE("renderer: a scene buffer that grows takes over what it held on the device, some of it in each frame, and none is written again") {
    constexpr int kRound = 10, kSamples = 600;
    constexpr size_t kAtlasBytes = size_t(12) << 20;
    Fixture b;
    Display d(b);
    b.stroke(0);
    const DeviceHandle atlas = scene_buffer(d, "atlas");
    // Whether the buffer that the last frame drew from holds all of these.
    const auto holds = [&](const char* name, std::span<const std::byte> all) {
        const std::vector<std::byte>& bytes = d.device.buffers.at(d.device.drawn_from.at(name));
        return bytes.size() >= all.size() && std::equal(all.begin(), all.end(), bytes.begin());
    };
    std::vector<ink::Sample> scribble;
    for (int i = 0; i < kSamples; ++i) scribble.push_back({float(i) * 4, 60 * std::sin(float(i) / 5), 0.5f, float(i) * kSampleMs});
    std::vector<uint64_t> written;
    uint64_t most_copied = 0;
    const auto round = [&] {
        for (int i = 0; i < kRound; ++i) {
            scribble[0].y += 1;
            ink::create(*b.w, scribble, red_brush());
        }
        d.device.written = d.device.copied = 0;
        CHECK(d.frame().refused.empty());
        written.push_back(d.device.written);
        most_copied = std::max(most_copied, d.device.copied);
        const GpuScene& s = d.renderer.scene();
        CHECK(holds("items", std::as_bytes(std::span(s.items()))));
        CHECK(holds("records", std::as_bytes(std::span(s.elements()))));
        CHECK(holds("order", std::as_bytes(std::span(s.order()))));
        CHECK(holds("atlas", d.device.line[atlas]));
    };
    // Each scribble takes a good part of a hundred kilobytes, so this many rounds are more than enough.
    while (d.device.line[atlas].size() < kAtlasBytes && written.size() < 150) round();
    CHECK(d.device.line[atlas].size() >= kAtlasBytes);
    std::vector<uint64_t> sorted = written;
    std::sort(sorted.begin(), sorted.end());
    MESSAGE(written.size() << " frames, usually " << sorted[sorted.size() / 2] << " bytes written, at most " << sorted.back() << "; at most " << most_copied << " bytes copied");
    CHECK(sorted.back() < 2 * sorted[sorted.size() / 2]);
    CHECK(most_copied > 0);
    CHECK(most_copied < kAtlasBytes / 2);
    CHECK_FALSE(d.device.invalid_buffer_write);
}

TEST_CASE("renderer keeps changed order after an earlier scene buffer allocation fails") {
    Fixture b;
    Id first = b.stroke(0);
    b.w->step();

    AllocationDevice device;
    DeviceHandle target = device.create_texture({64, 64, kWorkingFormat, kUseAttachment});
    Renderer renderer(*b.w, device, b.lib.order());
    Description scene;
    scene.scope = Scope::Instances;
    scene.query = renderer.scene().kinds();
    REQUIRE(validate(scene).empty());
    renderer.set_scene(put(*b.w, scene));

    ViewParams view{{20, 0, 0}, 1, {64, 64}, 1};
    RenderResult initial = renderer.render(view, target, 64, 64);
    REQUIRE(initial.refused.empty());
    REQUIRE(initial.scene_items == 1);
    REQUIRE(renderer.scene().items().size() == 1);
    REQUIRE(renderer.scene().order().size() == 1);
    REQUIRE(device.created_buffers.size() >= 4);

    DeviceHandle order_buffer = device.created_buffers[2];
    size_t item_capacity = device.buffers.at(device.created_buffers[0]).size();
    size_t order_capacity = device.buffers.at(order_buffer).size();
    size_t target_items = item_capacity / sizeof(Item) + 1;
    REQUIRE(target_items > renderer.scene().items().size());
    REQUIRE(target_items * sizeof(uint32_t) <= order_capacity);

    Placement raised = *b.w->get<Placement>(first);
    raised.layer = 1;
    b.w->set(first, raised);
    for (size_t i = renderer.scene().items().size(); i < target_items; ++i) b.stroke(float(10 * (i + 1)));
    b.w->step();

    device.fail_next_buffer_allocations = 1;
    RenderResult failed = renderer.render(view, target, 64, 64);
    REQUIRE(failed.refused.size() == 1);
    CHECK(failed.refused.front().reason.find("could not hold the scene's items") != std::string::npos);
    REQUIRE(device.failed_buffer_sizes.size() == 1);
    CHECK(device.failed_buffer_sizes.front() > item_capacity);
    REQUIRE(renderer.scene().items_drawn() == target_items);
    CHECK(element_at(renderer.scene(), 0) != first);
    CHECK(element_at(renderer.scene(), renderer.scene().order().size() - 1) == first);

    RenderResult recovered = renderer.render(view, target, 64, 64);
    CHECK(recovered.refused.empty());
    CHECK(recovered.scene_items == target_items);
    CHECK_FALSE(device.invalid_buffer_write);
    auto expected = std::as_bytes(std::span(renderer.scene().order()));
    const auto& uploaded = device.buffers.at(order_buffer);
    REQUIRE(expected.size() <= uploaded.size());
    CHECK(std::equal(expected.begin(), expected.end(), uploaded.begin()));
    device.destroy(target);
}

TEST_CASE("render scene: elements another method draws are left out") {
    Fixture b;
    Id here = b.stroke(0);
    Id streamed = b.stroke(10);
    b.w->set(streamed, RenderOn{RenderMethod::NodeEncode});
    GpuScene& s = b.start();
    CHECK(s.size() == 2);
    s.update(1u << uint32_t(RenderMethod::NodeEncode));
    REQUIRE(s.size() == 1);
    CHECK(element_at(s, 0) == streamed);
    b.w->set(here, RenderOn{RenderMethod::None});
    b.w->step();
    s.update(1u << uint32_t(RenderMethod::IPadNative));
    REQUIRE(s.size() == 1);
    CHECK(element_at(s, 0) == streamed);
}

TEST_CASE("render scene: what has a description, a model or a video to show has the area over its box until it can be drawn, and nothing else has one") {
    Fixture b;
    World& w = *b.w;
    const Bounds box{{-1, -2, 0}, {3, 4, 0}};
    const Id described = b.described(), boxless = b.described(), group = w.create(Id{}), model = w.create(Id{}), video = video::create(w, "no video", 8);
    w.set(described, box);
    w.set(group, Placement{});
    w.set(group, box);
    model::Model made;
    made.mesh = {7, 8};
    made.bmin = {-5, -6, -7};
    made.bmax = {5, 6, 7};
    w.set(model, Placement{});
    w.set(model, made);
    GpuScene& s = b.start();
    // The box that an entity's area covers; none without one.
    using Box = std::array<float, 4>;
    const auto area = [&](Id id) -> std::optional<Box> {
        std::optional<Box> out;
        for (const Segment& run : s.segments_of(id))
            for (uint32_t at = run.begin; at < run.end; ++at)
                if (const Item& i = s.items()[s.order()[at]]; element_of(s, s.order()[at]) == id) {
                    CHECK(i.kind == uint32_t(ItemKind::Outline));
                    const Vec4 colour = working_colour(kPlainLook);
                    CHECK((i.color.x == colour.x && i.color.y == colour.y && i.color.z == colour.z && i.color.w == colour.w));
                    out = Box{i.rect.x, i.rect.y, i.rect.z, i.rect.w};
                }
        return out;
    };
    const auto update = [&] {
        w.step();
        s.update(~0u);
    };
    // Drawn by a description, until the renderer finds that it can't be.
    CHECK_FALSE(area(described));
    CHECK_FALSE(area(model));
    for (const Id id : {described, boxless, model}) s.set_plain(id, true);
    update();
    CHECK(area(described) == Box{-1, -2, 3, 4});
    CHECK(area(model) == Box{-5, -6, 5, 6});
    CHECK(area(video) == Box{0, 0, video::kUnknownSize.x, video::kUnknownSize.y});
    CHECK_FALSE(area(boxless));
    CHECK_FALSE(area(group));

    w.set(described, Bounds{{0, 0, 0}, {9, 8, 0}});
    w.set(boxless, box);
    update();
    CHECK(area(described) == Box{0, 0, 9, 8});
    CHECK(area(boxless) == Box{-1, -2, 3, 4});
    w.remove<Bounds>(boxless);
    s.set_plain(described, false);
    update();
    CHECK_FALSE(area(boxless));
    CHECK_FALSE(area(described));
    s.set_plain(described, true);
    update();
    CHECK(area(described));

    // What a node draws for its streams has none.
    w.set(described, RenderOn{RenderMethod::NodeEncode});
    w.step();
    s.update(1u << uint32_t(RenderMethod::NodeEncode));
    CHECK_FALSE(area(described));
    update();
    CHECK(area(described));
    w.remove<RenderDescription>(described);
    w.remove<model::Model>(model);
    w.remove<video::Video>(video);
    update();
    for (const Id id : {described, model, video}) CHECK_FALSE(area(id));
}

TEST_CASE("render scene: its description validates and queries the kinds with makers") {
    Fixture b;
    GpuScene& s = b.start();
    std::vector<std::string> kinds = s.kinds();
    CHECK(kinds == std::vector<std::string>{"dv::image::Image", "dv::ink::Stroke", "dv::text::Text"});
    Description d = scene_description(Hash128{1, 2}, Hash128{3, 4}, kinds);
    CHECK(validate(d).empty());
    CHECK(features(d) == (kFeatureCompute | kFeatureIndirect));
}

TEST_CASE("renderer: a stroke that comes, goes or moves in the order writes few places of the draw order, among thousands") {
    Fixture b;
    Display d(b);
    d.row_arrives();
    const DeviceHandle order = scene_buffer(d, "order");
    while (d.drawn().size() < d.row.size()) REQUIRE(d.frame().refused.empty());
    const auto written = [&] {
        d.device.written_to.clear();
        CHECK(d.frame().refused.empty());
        return d.device.written_to[order] / sizeof(uint32_t);
    };
    constexpr uint64_t kFew = kRow / 4;
    const Id made = b.stroke(0);
    CHECK(written() < kFew);
    CHECK(entities_in(d.renderer.scene(), 0, d.renderer.scene().order().size()).back() == made);
    b.w->destroy(d.row[kRow / 2]);
    CHECK(written() < kFew);
    REQUIRE(order::to_back(*b.w, b.lib.order(), d.row[kRow - 10]));
    CHECK(written() < kFew);
    CHECK(entities_in(d.renderer.scene(), 0, d.renderer.scene().order().size()).front() == d.row[kRow - 10]);
    REQUIRE(order::place_above(*b.w, b.lib.order(), d.row[7], d.row[kRow / 3]));
    CHECK(written() < kFew);
    CHECK(written() == 0);
    const std::vector<std::byte>& there = d.device.newest(order);
    const auto wanted = std::as_bytes(std::span(d.renderer.scene().order()));
    CHECK(std::equal(wanted.begin(), wanted.end(), there.begin()));
}

TEST_CASE("render scene: after each of thousands of random changes the order and its runs are those of a full sort") {
    int there = 700, changes = 3000;
    SUBCASE("in a board where most go to their place one by one") {}
    SUBCASE("in a small board, where one pass puts most of them there") {
        there = 40;
        changes = 300;
    }
    constexpr size_t kGroups = 10;
    Fixture b;
    World& w = *b.w;
    std::mt19937 random(5);
    std::vector<Id> all;
    const auto any = [&] { return all[random() % all.size()]; };
    const auto stroke = [&] { all.push_back(b.stroke(float(random() % 50))); };
    for (int i = 0; i < there; ++i) stroke();
    GpuScene& s = b.start();
    for (int i = 0; i < changes; ++i) {
        const uint32_t what = random() % 12;
        const Id id = any();
        if (what < 4) {
            stroke();
        } else if (what == 4) {
            all.push_back(text::create(w, "Hi", b.font));
        } else if (what == 5) {
            all.push_back(random() % 2 ? b.image(2, 2) : b.described());
        } else if (what == 6 || what == 7) {
            w.destroy(id);
        } else if (what == 8) {
            order::place_above(w, b.lib.order(), id, any());
        } else if (what == 9) {
            if (random() % 2) order::to_back(w, b.lib.order(), id);
            else order::to_front(w, b.lib.order(), id);
        } else if (what == 10) {
            if (w.get<Placement>(id)) w.write<Placement>(id)->layer = int32_t(random() % 3) - 1;
        } else {
            // Into a group and out of it again.
            const Id group = all[random() % kGroups];
            if (id != group && !w.parent(group)) w.set_parent(id, w.parent(id) ? Id{} : group);
        }
        // Several changes in some steps, one in others.
        if (random() % 4) continue;
        w.step();
        s.update(~0u);
        std::erase_if(all, [&](Id one) { return !w.alive(one); });
        REQUIRE(all.size() >= kGroups);
        std::vector<Id> drawn;
        std::vector<DrawKey> others;
        for (Id one : all)
            if (w.has<RenderDescription>(one)) others.push_back(draw_key(*w.get<WorldPlacement>(one), one, b.lib.order()));
            else drawn.push_back(one);
        std::sort(others.begin(), others.end(), drawn_before);
        std::vector<Run> runs;
        for (const Segment& run : s.segments(others)) runs.push_back({entities_in(s, run.begin, run.end), run.image});
        REQUIRE(runs == sorted_anew(w, b.lib.order(), drawn, others));
        const std::vector<Id> in_order = entities_in(s, 0, s.order().size());
        REQUIRE(in_order.size() == drawn.size());
        const Id one = drawn[random() % drawn.size()];
        const std::vector<Segment> own = s.segments_of(one);
        REQUIRE(own.size() == 1);
        REQUIRE(entities_in(s, own[0].begin, own[0].end) == std::vector<Id>{one});
    }
}

TEST_CASE("render scene: a large group that gets another place in the order costs not much more than one that only moves, and leaves the order that of a full sort") {
    constexpr int kStrokes = 30000, kRounds = 5;
    constexpr double kNotMuchMore = 12;
    Fixture b;
    World& w = *b.w;
    const Id group = w.create(b.lib.root());
    w.set(group, Placement{});
    std::vector<Id> all;
    for (int i = 0; i < kStrokes; ++i) {
        all.push_back(b.stroke(float(i % 50)));
        w.set_parent(all.back(), i % 3 ? group : b.lib.root());
    }
    GpuScene& s = b.start();
    double moved = std::numeric_limits<double>::infinity(), placed = moved;
    const auto update = [&](double& quickest) {
        w.step();
        const double before = thread_ran_ms();
        s.update(~0u);
        quickest = std::min(quickest, thread_ran_ms() - before);
        const std::vector<Segment> runs = s.segments({});
        REQUIRE(runs.size() == 1);
        CHECK(entities_in(s, runs[0].begin, runs[0].end) == sorted_anew(w, b.lib.order(), all, {})[0].entities);
    };
    for (int round = 0; round < kRounds; ++round) {
        w.write<Placement>(group)->pos.x = round + 1;
        update(moved);
        round % 2 ? order::to_back(w, b.lib.order(), group) : order::to_front(w, b.lib.order(), group);
        update(placed);
    }
    MESSAGE(placed << " ms, and " << moved << " ms where it only moves");
    CHECK(placed < kNotMuchMore * moved);
}

TEST_CASE("render scene: hundreds of strokes put above the same one, each in its own frame, leave the order that of a full sort") {
    constexpr int kThere = 700, kPut = 300;
    Fixture b;
    World& w = *b.w;
    std::vector<Id> all;
    for (int i = 0; i < kThere; ++i) all.push_back(b.stroke(float(i % 50)));
    const Id below = all[kThere / 3];
    GpuScene& s = b.start();
    for (int i = 0; i < kPut; ++i) {
        all.push_back(b.stroke(float(i % 50)));
        REQUIRE(order::place_above(w, b.lib.order(), all.back(), below));
        w.step();
        s.update(~0u);
        std::vector<Run> runs;
        for (const Segment& run : s.segments({})) runs.push_back({entities_in(s, run.begin, run.end), run.image});
        REQUIRE(runs == sorted_anew(w, b.lib.order(), all, {}));
    }
}
