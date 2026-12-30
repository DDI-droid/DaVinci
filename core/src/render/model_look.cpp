#include "davinci/render/model_look.hpp"

#include <stb_image.h>
#include <stb_rect_pack.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <memory>

#include "../lib/model_mesh.hpp"
#include "davinci/render/colour.hpp"
#include "davinci/render/gpu_scene.hpp"

namespace dv::render {

namespace {

constexpr uint32_t kPixel = 4;
// The bytes of an indexed draw's counts: the mesh begins with those of its solid parts, then those of the others.
constexpr uint32_t kIndexedArgs = 20;
// The most pixels along a side of a model's texture, which then takes 144 MB.
constexpr uint32_t kMostSide = 6144;

struct PicturesHead {
    uint32_t width = 1, height = 1, count = 0;
};
struct PlacedPicture {
    uint32_t x, y, width, height, colours, at, bytes;
};

Resource from_world(std::string name, Kind kind, Source source) {
    Resource r;
    r.name = std::move(name);
    r.kind = kind;
    r.origin = Origin::World;
    r.world.source = source;
    return r;
}

Resource from_model(std::string field, Kind kind, std::string view) {
    Resource r = from_world(field, kind, Source::Payload);
    r.world.type = Reflect<model::Model>::name;
    r.world.field = std::move(field);
    r.world.view = std::move(view);
    return r;
}

// Linear light to and from 8-bit sRGB, in steps fine enough for the darkest colours.
struct Srgb {
    static constexpr int kSteps = 1 << 14;
    std::array<float, 256> light;
    std::array<uint8_t, kSteps + 1> codes;

    Srgb() {
        for (size_t i = 0; i < light.size(); ++i) light[i] = srgb_to_linear(float(i) / 255);
        for (int i = 0, code = 0; i <= kSteps; ++i) {
            while (code < 255 && srgb_to_linear((float(code) + 0.5f) / 255) < float(i) / kSteps) ++code;
            codes[size_t(i)] = uint8_t(code);
        }
    }
    uint8_t code(float of) const { return codes[size_t(of * kSteps + 0.5f)]; }
};

const Srgb& srgb() {
    static const Srgb table;
    return table;
}

struct Pixels {
    uint8_t* at;
    size_t row;
    uint32_t width, height;
};

// Half as wide and high, into `to`, which may be where it is; each pixel has the light of four, the more opaque ones counting more.
Pixels halve(const Pixels& from, uint8_t* to, size_t row) {
    const Srgb& table = srgb();
    const Pixels half{to, row, std::max(from.width / 2, 1u), std::max(from.height / 2, 1u)};
    for (uint32_t y = 0; y < half.height; ++y)
        for (uint32_t x = 0; x < half.width; ++x) {
            float light[3] = {}, opacity = 0;
            uint32_t alpha = 2;
            for (uint32_t k = 0; k < 4; ++k) {
                const uint8_t* p = from.at + std::min(2 * y + k / 2, from.height - 1) * from.row + size_t(std::min(2 * x + k % 2, from.width - 1)) * kPixel;
                const float weight = float(p[3]) + 0.001f;
                for (int c = 0; c < 3; ++c) light[c] += table.light[p[c]] * weight;
                opacity += weight;
                alpha += p[3];
            }
            uint8_t* const out = to + y * row + size_t(x) * kPixel;
            for (int c = 0; c < 3; ++c) out[c] = table.code(light[c] / opacity);
            out[3] = uint8_t(alpha / 4);
        }
    return half;
}

// The picture and its halves, where the shader looks for them; its place stays white when it can't be decoded.
void decode(const PlacedPicture& p, std::span<const std::byte> encoded, GpuData& out) {
    int width = 0, height = 0, channels = 0;
    const std::unique_ptr<stbi_uc, void (*)(void*)> decoded(
        stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(encoded.data()), int(encoded.size()), &width, &height, &channels, int(kPixel)), stbi_image_free);
    if (!decoded) return;
    Pixels from{decoded.get(), size_t(width) * kPixel, uint32_t(width), uint32_t(height)};
    // The texture is read as sRGB, so plain numbers are written as if they were light.
    if (!p.colours)
        for (size_t i = 0; i < from.row * from.height; ++i) from.at[i] = srgb().code(float(from.at[i]) / 255);
    while (from.width > p.width || from.height > p.height) from = halve(from, from.at, from.row);
    if (from.width != p.width || from.height != p.height) return;
    const size_t row = size_t(out.width) * kPixel;
    const auto at = [&](uint32_t x, uint32_t y) { return reinterpret_cast<uint8_t*>(out.bytes.data()) + y * row + size_t(x) * kPixel; };
    for (uint32_t y = 0; y < p.height; ++y) std::memcpy(at(p.x, p.y + y), from.at + y * from.row, size_t(p.width) * kPixel);
    from = {at(p.x, p.y), row, p.width, p.height};
    for (uint32_t level = 1; p.width >> level && p.height >> level; ++level) from = halve(from, at(p.x + p.width, p.y + p.height - (p.height >> (level - 1))), row);
}

} // namespace

Description model_description(Hash128 shader) {
    enum : uint32_t { kTarget, kView, kElement, kMesh, kPictures, kDepth };
    Resource depth;
    depth.name = "depth";
    depth.kind = Kind::Texture;
    depth.format = Format::Depth32Float;
    Description d;
    d.resources = {from_world("target", Kind::Texture, Source::Target), from_world("view", Kind::Buffer, Source::View),
                   from_world("element", Kind::Buffer, Source::Element), from_model("mesh", Kind::Buffer, kModelMeshView),
                   from_model("pictures", Kind::Texture, kModelPicturesView), depth};
    Pass pass;
    pass.name = "model";
    pass.color = {{kTarget, Load::Keep, {}}};
    pass.depth = {kDepth, Load::Clear, {1, 0, 0, 0}};
    for (const bool solid : {true, false}) {
        Pipeline p;
        p.shader = shader;
        p.vertex = "model_vertex";
        p.fragment = solid ? "solid_fragment" : "see_through_fragment";
        p.blend = solid ? Blend::Replace : Blend::Over;
        p.depth = Depth::TestWrite;
        Command draw;
        draw.action = Action::DrawIndexed;
        draw.pipeline = uint32_t(d.pipelines.size());
        draw.binds = {{"view", kView}, {"element", kElement}, {"mesh", kMesh}, {"pictures", kPictures}};
        draw.indices = draw.indirect = kMesh;
        draw.indirect_offset = solid ? 0 : kIndexedArgs;
        d.pipelines.push_back(std::move(p));
        pass.commands.push_back(std::move(draw));
    }
    d.passes = {std::move(pass)};
    return d;
}

Hash128 models_look(World& w) {
    Hash128 look;
    w.query<const SceneShaders>().each([&](Id, const SceneShaders& s) { look = s.models; });
    return look;
}

std::vector<std::byte> pack_model_pictures(std::span<ModelPicture> pictures) {
    std::vector<stbrp_rect> places(pictures.size());
    for (ModelPicture& p : pictures) {
        int width = 0, height = 0, channels = 0;
        if (!stbi_info_from_memory(reinterpret_cast<const stbi_uc*>(p.encoded.data()), int(p.encoded.size()), &width, &height, &channels)) width = height = 0;
        p.width = uint32_t(width);
        p.height = uint32_t(height);
    }
    // Nearly square, and halved until all have a place.
    for (bool fits = pictures.empty(); !fits;) {
        double area = 0;
        int widest = 1;
        for (size_t i = 0; i < pictures.size(); ++i) {
            places[i] = {0, int(pictures[i].width + pictures[i].width / 2), int(pictures[i].height), 0, 0, 0};
            area += double(places[i].w) * places[i].h;
            widest = std::max(widest, places[i].w);
        }
        const int side = std::max(widest, int(std::ceil(std::sqrt(area))));
        std::vector<stbrp_node> nodes(static_cast<size_t>(side));
        stbrp_context context;
        if (side <= int(kMostSide)) {
            stbrp_init_target(&context, side, int(kMostSide), nodes.data(), side);
            fits = stbrp_pack_rects(&context, places.data(), int(places.size())) != 0;
        }
        for (ModelPicture& p : pictures) {
            if (fits || !p.width) continue;
            p.width = std::max(p.width / 2, 1u);
            p.height = std::max(p.height / 2, 1u);
        }
    }
    const auto read = [](const ModelPicture& p) { return p.width != 0; };
    PicturesHead head{1, 1, uint32_t(std::count_if(pictures.begin(), pictures.end(), read))};
    std::vector<PlacedPicture> placed;
    size_t end = sizeof(head) + head.count * sizeof(PlacedPicture);
    for (size_t i = 0; i < pictures.size(); ++i) {
        ModelPicture& p = pictures[i];
        if (!read(p)) continue;
        p.x = uint32_t(places[i].x);
        p.y = uint32_t(places[i].y);
        head.width = std::max(head.width, p.x + uint32_t(places[i].w));
        head.height = std::max(head.height, p.y + p.height);
        placed.push_back({p.x, p.y, p.width, p.height, p.colours, uint32_t(end), uint32_t(p.encoded.size())});
        end += p.encoded.size();
    }
    std::vector<std::byte> out(sizeof(head) + placed.size() * sizeof(PlacedPicture));
    std::memcpy(out.data(), &head, sizeof(head));
    if (!placed.empty()) std::memcpy(out.data() + sizeof(head), placed.data(), placed.size() * sizeof(PlacedPicture));
    out.reserve(end);
    for (const ModelPicture& p : pictures)
        if (read(p)) out.insert(out.end(), p.encoded.begin(), p.encoded.end());
    return out;
}

bool model_mesh_view(std::span<const std::byte> payload, GpuData& out, std::string& error) {
    if (!model::whole(payload)) {
        error = "the model's mesh can't be read";
        return false;
    }
    out.kind = Kind::Buffer;
    out.bytes.assign(payload.begin(), payload.end());
    return true;
}

uint64_t model_pictures_bytes(std::span<const std::byte> payload) {
    PicturesHead head;
    if (payload.size() < sizeof(head)) return 0;
    std::memcpy(&head, payload.data(), sizeof(head));
    return uint64_t(std::min(head.width, kMostSide)) * std::min(head.height, kMostSide) * kPixel;
}

bool model_pictures_view(std::span<const std::byte> payload, GpuData& out, std::string& error) {
    error = "the model's pictures can't be read";
    PicturesHead head;
    if (payload.size() < sizeof(head)) return false;
    std::memcpy(&head, payload.data(), sizeof(head));
    const std::span<const std::byte> after = payload.subspan(sizeof(head));
    if (!head.width || !head.height || head.width > kMostSide || head.height > kMostSide || head.count > after.size() / sizeof(PlacedPicture)) return false;
    out.kind = Kind::Texture;
    out.format = Format::RGBA8Srgb;
    out.width = head.width;
    out.height = head.height;
    // White, which leaves a material as its numbers say it is.
    out.bytes.assign(size_t(head.width) * head.height * kPixel, std::byte{0xFF});
    for (uint32_t i = 0; i < head.count; ++i) {
        PlacedPicture p;
        std::memcpy(&p, after.data() + i * sizeof(p), sizeof(p));
        const bool inside = p.width && p.height && p.width <= kMostSide && uint64_t(p.x) + p.width + p.width / 2 <= head.width &&
                            uint64_t(p.y) + p.height <= head.height && uint64_t(p.at) + p.bytes <= payload.size();
        if (!inside) return false;
        decode(p, payload.subspan(p.at, p.bytes), out);
    }
    error.clear();
    return true;
}

} // namespace dv::render
