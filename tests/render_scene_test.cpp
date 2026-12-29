#include <doctest/doctest.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <unordered_map>
#include <vector>

#include "../core/src/render/lasso_lines.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/lasso.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/text.hpp"
#include "davinci/render/colour.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "davinci/render/renderer.hpp"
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
    DeviceHandle next_handle = 1;
    uint32_t fail_next_buffer_allocations = 0;
    bool invalid_buffer_write = false;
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
        std::copy(bytes.begin(), bytes.end(), it->second.begin() + std::vector<std::byte>::difference_type(offset));
    }
    void zero_buffer(DeviceHandle handle) override {
        auto it = buffers.find(handle);
        if (it != buffers.end()) std::fill(it->second.begin(), it->second.end(), std::byte{});
    }
    void write_texture(DeviceHandle, std::span<const std::byte>) override {}
    void begin_render_pass(const RenderPassInfo&) override {}
    void end_render_pass() override {}
    void execute(const Call&) override {}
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
    CHECK_FALSE(s.atlas().texels().empty());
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
    s.take_order_changed();
    s.take_items_written();
    s.take_elements_written();
    draw();
    CHECK_FALSE(s.take_order_changed());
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
    REQUIRE(renderer.scene().order().size() == target_items);
    CHECK(element_at(renderer.scene(), 0) != first);
    CHECK(element_at(renderer.scene(), renderer.scene().order().size() - 1) == first);

    RenderResult recovered = renderer.render(view, target, 64, 64);
    CHECK(recovered.refused.empty());
    CHECK(recovered.scene_items == renderer.scene().order().size());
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

TEST_CASE("render scene: its description validates and queries the kinds with makers") {
    Fixture b;
    GpuScene& s = b.start();
    std::vector<std::string> kinds = s.kinds();
    CHECK(kinds == std::vector<std::string>{"dv::image::Image", "dv::ink::Stroke", "dv::text::Text"});
    Description d = scene_description(Hash128{1, 2}, Hash128{3, 4}, kinds);
    CHECK(validate(d).empty());
    CHECK(features(d) == (kFeatureCompute | kFeatureIndirect));
}
