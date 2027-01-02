// The library's kinds in the GPU scene, and the description that culls and draws it.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "davinci/lib/hud.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/text.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/colour.hpp"
#include "davinci/render/cover.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "davinci/render/model_look.hpp"
#include "davinci/render/payload_view.hpp"
#include "davinci/render/shader.hpp"

namespace dv::render {

namespace {

// Items per cull workgroup, segments per draw workgroup, and an item's vertices: two triangles per hb-gpu band.
constexpr uint32_t kSceneGroup = 256, kSegmentGroup = 64, kQuadVertices = 6, kItemVertices = kQuadVertices * kMaxBands;
// Bytes per item of each culling buffer, and per segment of the draws.
constexpr uint32_t kWordBytes = 4, kDrawBytes = 16;

// Each glyph's box, in font units with y up, placed at its pen position at run.size board units to the em, y down.
void make_text(World& w, Id id, ItemBuilder& out) {
    const text::Text* t = w.get<text::Text>(id);
    if (!t) return;
    const Payloads::For look(w.payloads(), id);
    text::GlyphRuns g = text::glyph_runs(w, id);
    // Its layout isn't here yet, or a font of it.
    if (look.missed()) out.wait();
    Vec4 color = working_colour(t->style.color);
    for (const text::Run& run : g.runs)
        for (uint32_t i = run.first; i < run.first + run.count && i < g.glyphs.size(); ++i) {
            const text::Glyph& glyph = g.glyphs[i];
            if (glyph.font >= g.fonts.size()) continue;
            Lookup l = out.atlas().glyph(w, g.fonts[glyph.font].payload, g.fonts[glyph.font].weight, glyph.id);
            if (l.found == Found::Waiting) out.wait();
            if (l.found != Found::Ready) continue;
            const Vec4& b = l.blob->box;
            float s = run.size / l.blob->scale;
            out.outline({glyph.x + b.x * s, glyph.y - b.w * s, glyph.x + b.z * s, glyph.y - b.y * s}, {b.x, b.w, b.z, b.y}, l, color);
        }
}

// The stroke's outline as one blob, keyed by its points, so a stroke being drawn takes a new blob only when it changes.
void make_ink(World& w, Id id, ItemBuilder& out) {
    const ink::Stroke* s = w.get<ink::Stroke>(id);
    if (!s) return;
    std::vector<Vec2> points = ink::outline(w, id);
    if (points.size() < 3) {
        if (s->noutline) out.wait();
        return;
    }
    Lookup l = out.encoded(std::move(points));
    if (l.found != Found::Ready) return;
    const Blob& b = *l.blob;
    Vec4 rect{b.origin.x + b.box.x / b.scale, b.origin.y + b.box.y / b.scale, b.origin.x + b.box.z / b.scale, b.origin.y + b.box.w / b.scale};
    out.outline(rect, b.box, l, working_colour(s->brush.color));
}

// A HUD shape uses the same encoded outlines and item drawing as ink.
void make_hud_shape(World& w, Id id, ItemBuilder& out) {
    const hud::Shape* shape = w.get<hud::Shape>(id);
    if (!shape || shape->size.x <= 0 || shape->size.y <= 0) return;
    const float width = shape->size.x, height = shape->size.y;
    const float r = std::clamp(shape->radius, 0.f, std::min(width, height) / 2);
    std::vector<Vec2> points;
    if (r == 0) points = {{0, 0}, {width, 0}, {width, height}, {0, height}};
    else {
        constexpr float half_pi = 1.57079632679f;
        const Vec2 centers[] = {{width - r, r}, {width - r, height - r}, {r, height - r}, {r, r}};
        for (int corner = 0; corner < 4; ++corner)
            for (int n = 0; n <= 8; ++n) {
                float a = (float(corner) - 1 + float(n) / 8) * half_pi;
                points.push_back({centers[corner].x + r * std::cos(a), centers[corner].y + r * std::sin(a)});
            }
    }
    Lookup l = out.encoded(std::move(points));
    if (l.found != Found::Ready) return;
    const Blob& b = *l.blob;
    Vec4 rect{b.origin.x + b.box.x / b.scale, b.origin.y + b.box.y / b.scale, b.origin.x + b.box.z / b.scale, b.origin.y + b.box.w / b.scale};
    out.outline(rect, b.box, l, working_colour(shape->color));
}

void make_image(World& w, Id id, ItemBuilder& out) {
    Bounds b;
    if (image::bounds(w, id, b)) out.image({b.min.x, b.min.y, b.max.x, b.max.y}, {1, 1, 1, 1});
}

Resource from_world(std::string name, Kind kind, Source source) {
    Resource r;
    r.name = std::move(name);
    r.kind = kind;
    r.origin = Origin::World;
    r.world.source = source;
    return r;
}

Resource scratch(std::string name, uint32_t per_instance, uint32_t per_segment = 0, uint64_t bytes = 0) {
    Resource r;
    r.name = std::move(name);
    r.per_instance = per_instance;
    r.per_segment = per_segment;
    r.bytes = bytes;
    return r;
}

Pass compute_pass(std::string name, uint32_t pipeline, std::vector<Bind> binds, Count groups) {
    Command c;
    c.action = Action::Dispatch;
    c.pipeline = pipeline;
    c.binds = std::move(binds);
    c.count[0] = groups;
    Pass p;
    p.name = std::move(name);
    p.kind = PassKind::Compute;
    p.commands = {c};
    return p;
}

} // namespace

void add_ready_made_makers(GpuScene& scene) {
    scene.add_maker(Reflect<hud::Shape>::name, make_hud_shape);
    scene.add_maker(Reflect<text::Text>::name, make_text);
    scene.add_maker(Reflect<ink::Stroke>::name, make_ink, {Reflect<ink::Unsettled>::name});
    scene.add_maker(Reflect<image::Image>::name, make_image);
}

// Cull, count per workgroup, scan, compact in draw order, write each segment's draw; then one draw per segment.
Description scene_description(Hash128 cull, Hash128 draw, std::vector<std::string> kinds) {
    enum : uint32_t { kTarget, kView, kCounts, kItems, kElements, kOrder, kSegments, kAtlas, kImage, kSampler, kVisible, kBlockCounts, kBlockOffsets, kPrefix, kCompacted, kDraws };
    Description d;
    d.scope = Scope::Instances;
    d.query = std::move(kinds);
    Resource picture = from_world("image", Kind::Texture, Source::Payload);
    picture.world.type = Reflect<image::Image>::name;
    picture.world.field = "encoded";
    picture.world.view = kImageView;
    Resource sampler;
    sampler.name = "image_sampler";
    sampler.kind = Kind::Sampler;
    sampler.origin = Origin::Constant;
    d.resources = {from_world("target", Kind::Texture, Source::Target),
                   from_world("view", Kind::Buffer, Source::View),
                   from_world("counts", Kind::Buffer, Source::Counts),
                   from_world("items", Kind::Buffer, Source::Instances),
                   from_world("elements", Kind::Buffer, Source::Elements),
                   from_world("order", Kind::Buffer, Source::Order),
                   from_world("segments", Kind::Buffer, Source::Segments),
                   from_world("atlas", Kind::Buffer, Source::Atlas),
                   picture,
                   sampler,
                   scratch("visible", kWordBytes),
                   scratch("block_counts", kWordBytes),
                   scratch("block_offsets", kWordBytes, 0, kWordBytes),
                   scratch("prefix", kWordBytes),
                   scratch("compacted", kWordBytes),
                   scratch("draws", 0, kDrawBytes)};
    for (const char* entry : {"scene_cull", "scene_scan", "scene_compact", "scene_draws"}) {
        Pipeline p;
        p.shader = cull;
        p.compute = entry;
        d.pipelines.push_back(p);
    }
    Pipeline quads;
    quads.shader = draw;
    quads.vertex = "scene_vertex";
    quads.fragment = "scene_fragment";
    quads.topology = Topology::Triangles;
    d.pipelines.push_back(quads);
    d.passes = {compute_pass("cull", 0,
                             {{"view", kView}, {"counts", kCounts}, {"items", kItems}, {"elements", kElements}, {"order", kOrder},
                              {"visible_out", kVisible}, {"block_counts_out", kBlockCounts}},
                             Count::instances(kSceneGroup)),
                compute_pass("scan", 1, {{"counts", kCounts}, {"block_counts", kBlockCounts}, {"block_offsets_out", kBlockOffsets}}, Count::of(1)),
                compute_pass("compact", 2,
                             {{"counts", kCounts}, {"order", kOrder}, {"visible", kVisible}, {"block_offsets", kBlockOffsets}, {"prefix_out", kPrefix},
                              {"compacted_out", kCompacted}},
                             Count::instances(kSceneGroup)),
                compute_pass("draws", 3,
                             {{"counts", kCounts}, {"segments", kSegments}, {"prefix", kPrefix}, {"block_offsets", kBlockOffsets}, {"draws_out", kDraws}},
                             Count::segments(kSegmentGroup))};
    Command shown;
    shown.pipeline = 4;
    shown.binds = {{"view", kView}, {"items", kItems}, {"elements", kElements}, {"compacted", kCompacted},
                   {"atlas", kAtlas}, {"image", kImage}, {"image_sampler", kSampler}};
    shown.count[0] = Count::of(kItemVertices);
    shown.indirect = kDraws;
    shown.per_segment = true;
    Pass drawing;
    drawing.name = "draw";
    drawing.color = {{kTarget, Load::Keep, {}}};
    drawing.commands = {shown};
    d.passes.push_back(drawing);
    return d;
}

std::string share_scene(World& w, Hash128 cull, Hash128 draw, Hash128 video, Hash128 model) {
    SceneShaders scene{cull, draw, video, put(w, model_description(model)), {}};
    w.payloads().pin(scene.models, true);
    uint32_t named = 0;
    // No entity may name them yet, so their payloads are pinned here.
    for (const Hash128 record : {cull, draw, video, model}) {
        std::string error;
        const std::optional<Shader> shader = get_shader(w, record, &error);
        if (!shader) return "a scene shader cannot be read: " + error;
        w.payloads().pin(record, true);
        if (shader->spirv) w.payloads().pin(shader->spirv, true);
        for (const EntryPoint& entry : shader->entries) {
            if (!entry.msl) continue;
            if (named == kSceneEntries) return "the scene's shaders have more than " + std::to_string(kSceneEntries) + " entry points";
            w.payloads().pin(entry.msl, true);
            scene.msl[named++] = entry.msl;
        }
    }
    const auto name_on = [scene](World& world, Id board) {
        const SceneShaders* now = world.get<SceneShaders>(board);
        if (!now || std::memcmp(now, &scene, sizeof(scene)) != 0) world.set(board, scene);
    };
    std::vector<Id> boards;
    w.query<const machines::Board>().each([&](Id id, const machines::Board&) { boards.push_back(id); });
    for (const Id board : boards) name_on(w, board);
    w.remove_observer("dv.scene");
    w.on_add<machines::Board>("dv.scene", name_on);
    return {};
}

} // namespace dv::render
