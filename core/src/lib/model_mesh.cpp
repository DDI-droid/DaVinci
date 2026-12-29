#include "model_mesh.hpp"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string_view>

#include "cgltf.h"
#include "davinci/payloads.hpp"
#include "davinci/render/model_look.hpp"

// A glTF file into the mesh that shaders/model.slang reads; each struct here is laid out as it is there.
namespace dv::model {

namespace {

struct IndexedDraw {
    uint32_t indices = 0, instances = 1, first = 0, vertex_offset = 0, first_instance = 0;
    bool operator==(const IndexedDraw&) const = default;
};

// How the mesh begins; its indices, its materials and its vertices follow.
struct Head {
    IndexedDraw solid, see_through;
    // The word each begins at.
    uint32_t materials = 0, vertices = 0;
    // How far it reaches from its origin along each axis.
    Vec3 reach;
};
constexpr uint32_t kIndices = sizeof(Head) / sizeof(uint32_t);

struct Vertex {
    Vec3 at;
    uint32_t normal;
    Vec2 uv;
    uint32_t material;
};

enum Slot : uint32_t { kBase, kMetalRough, kEmissive, kSlots };

struct Material {
    float base[4] = {1, 1, 1, 1};
    float emissive[3] = {};
    // Less opaque parts are left out and the others solid; below zero, a part is as see-through as it says.
    float cutoff = 0;
    float metal = 1, rough = 1;
    float pad[2] = {};
    // Where each picture lies on the texture: x, y, width and height, which is 0 where there is none.
    float pictures[kSlots][4] = {};
};
static_assert(sizeof(Head) == 60 && sizeof(Vertex) == 28 && sizeof(Material) == 96);

// The mesh's bytes are a multiple of this, as a GPU buffer's are, so it goes there without another copy.
constexpr size_t kWhole = 16;
// The shader works out the normals of a vertex that has none.
constexpr uint32_t kNoNormal = 0x80008000;
constexpr const char* kUnreadable = "can't be read as glTF";
constexpr const char* kElsewhere = "keeps buffers or pictures in other files, which aren't here; a .glb has all in one";

struct Closed {
    void operator()(cgltf_data* gl) const { cgltf_free(gl); }
};
using Gltf = std::unique_ptr<cgltf_data, Closed>;

// glTF has y up and the front towards +z; on a board y goes down and z into the screen.
Vec3 to_board(Vec3 v) { return {v.x, -v.y, -v.z}; }

Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }

Vec3 sum(Vec3 a, float x, Vec3 b, float y, Vec3 c, float z) {
    return {a.x * x + b.x * y + c.x * z, a.y * x + b.y * y + c.y * z, a.z * x + b.z * y + c.z * z};
}

// A direction as a point of an octahedron unfolded into a square, 16 bits each way.
uint32_t octahedral(Vec3 n) {
    const float size = std::abs(n.x) + std::abs(n.y) + std::abs(n.z);
    if (!(size > 0) || !std::isfinite(size)) return kNoNormal;
    float u = n.x / size, v = n.y / size;
    if (n.z < 0) {
        const float across = std::copysign(1 - std::abs(v), u);
        v = std::copysign(1 - std::abs(u), v);
        u = across;
    }
    const auto coded = [](float f) { return uint32_t(uint16_t(int16_t(std::lround(f * 32767)))); };
    return coded(u) | coded(v) << 16;
}

const cgltf_accessor* values_of(const cgltf_primitive& p, cgltf_attribute_type type, int index = 0) {
    for (cgltf_size i = 0; i < p.attributes_count; ++i)
        if (p.attributes[i].type == type && p.attributes[i].index == index) return p.attributes[i].data;
    return nullptr;
}

// All values of `width` floats each, or none when it has no such values.
std::vector<float> floats(const cgltf_accessor* from, cgltf_size width) {
    if (!from || cgltf_num_components(from->type) != width) return {};
    std::vector<float> out(from->count * width);
    if (cgltf_accessor_unpack_floats(from, out.data(), out.size()) != out.size()) out.clear();
    return out;
}

bool lies_elsewhere(const char* uri) { return uri && !std::string_view(uri).starts_with("data:"); }

using Decoded = std::unique_ptr<void, void (*)(void*)>;

// A picture as the file has it, a part of its buffer or text in it; empty when it lies outside the file.
std::span<const std::byte> encoded_picture(const cgltf_image& image, std::vector<Decoded>& decoded) {
    if (image.buffer_view) {
        const uint8_t* data = cgltf_buffer_view_data(image.buffer_view);
        return {reinterpret_cast<const std::byte*>(data), data ? image.buffer_view->size : 0};
    }
    const std::string_view uri = image.uri ? image.uri : "";
    constexpr std::string_view kText = ";base64,";
    const size_t at = uri.find(kText);
    if (at == uri.npos) return {};
    std::string_view text = uri.substr(at + kText.size());
    while (text.ends_with('=')) text.remove_suffix(1);
    void* bytes = nullptr;
    const cgltf_options options{};
    const size_t size = text.size() * 3 / 4;
    if (cgltf_load_buffer_base64(&options, size, text.data(), &bytes) != cgltf_result_success) return {};
    decoded.emplace_back(bytes, std::free);
    return {static_cast<const std::byte*>(bytes), size};
}

class Maker {
public:
    explicit Maker(const cgltf_data& gl) : gl_(gl) {
        materials_.resize(gl.materials_count + 1);
        for (cgltf_size i = 0; i < gl.materials_count; ++i) take_material(gl.materials[i], uint32_t(i + 1));
    }
    void take(const cgltf_node& node);
    Made done();

private:
    struct Shown {
        uint32_t material, slot;
        size_t picture;
    };
    void take_material(const cgltf_material& from, uint32_t material);
    void take_picture(const cgltf_texture_view& from, uint32_t material, Slot slot);

    const cgltf_data& gl_;
    std::vector<uint32_t> solid_, see_through_;
    std::vector<Material> materials_;
    std::vector<Vertex> vertices_;
    std::vector<render::ModelPicture> pictures_;
    std::vector<const cgltf_image*> images_;
    std::vector<Shown> shown_;
    std::vector<Decoded> decoded_;
    bool lacks_picture_ = false;
    Vec3 min_{FLT_MAX, FLT_MAX, FLT_MAX}, max_{-FLT_MAX, -FLT_MAX, -FLT_MAX};
};

void Maker::take_material(const cgltf_material& from, uint32_t material) {
    const cgltf_pbr_metallic_roughness& look = from.pbr_metallic_roughness;
    Material& m = materials_[material];
    std::copy_n(look.base_color_factor, 4, m.base);
    std::copy_n(from.emissive_factor, 3, m.emissive);
    m.metal = look.metallic_factor;
    m.rough = look.roughness_factor;
    m.cutoff = from.alpha_mode == cgltf_alpha_mode_mask ? from.alpha_cutoff : -1;
    take_picture(look.base_color_texture, material, kBase);
    take_picture(look.metallic_roughness_texture, material, kMetalRough);
    take_picture(from.emissive_texture, material, kEmissive);
}

// Each picture is taken once, however many materials show it.
void Maker::take_picture(const cgltf_texture_view& from, uint32_t material, Slot slot) {
    const cgltf_image* image = from.texture ? from.texture->image : nullptr;
    if (!image) return;
    lacks_picture_ |= lies_elsewhere(image->uri);
    const bool colours = slot != kMetalRough;
    size_t i = 0;
    while (i < images_.size() && (images_[i] != image || pictures_[i].colours != colours)) ++i;
    if (i == images_.size()) {
        images_.push_back(image);
        pictures_.push_back({encoded_picture(*image, decoded_), colours});
    }
    shown_.push_back({material, slot, i});
}

// The node's triangles, where it stands in the model.
void Maker::take(const cgltf_node& node) {
    float m[16];
    cgltf_node_transform_world(&node, m);
    const Vec3 x{m[0], m[1], m[2]}, y{m[4], m[5], m[6]}, z{m[8], m[9], m[10]}, moved{m[12], m[13], m[14]};
    // Normals stay at right angles to a surface that is scaled more one way than another.
    const Vec3 nx = cross(y, z), ny = cross(z, x), nz = cross(x, y);
    for (cgltf_size k = 0; k < node.mesh->primitives_count; ++k) {
        const cgltf_primitive& p = node.mesh->primitives[k];
        const std::vector<float> at = floats(values_of(p, cgltf_attribute_type_position), 3);
        const size_t count = at.size() / 3;
        if (p.type != cgltf_primitive_type_triangles || !count) continue;
        std::vector<uint32_t> indices(p.indices ? p.indices->count : count);
        if (!p.indices)
            for (uint32_t i = 0; i < indices.size(); ++i) indices[i] = i;
        else if (cgltf_accessor_unpack_indices(p.indices, indices.data(), sizeof(uint32_t), indices.size()) != indices.size()) continue;
        indices.resize(indices.size() / 3 * 3);
        const int uvs = p.material ? p.material->pbr_metallic_roughness.base_color_texture.texcoord : 0;
        const std::vector<float> normal = floats(values_of(p, cgltf_attribute_type_normal), 3), uv = floats(values_of(p, cgltf_attribute_type_texcoord, uvs), 2);
        const uint32_t material = p.material ? uint32_t(cgltf_material_index(&gl_, p.material) + 1) : 0, first = uint32_t(vertices_.size());
        vertices_.reserve(vertices_.size() + count);
        for (size_t i = 0; i < count; ++i) {
            Vec3 v = sum(x, at[i * 3], y, at[i * 3 + 1], z, at[i * 3 + 2]);
            v = to_board({v.x + moved.x, v.y + moved.y, v.z + moved.z});
            min_ = {std::min(min_.x, v.x), std::min(min_.y, v.y), std::min(min_.z, v.z)};
            max_ = {std::max(max_.x, v.x), std::max(max_.y, v.y), std::max(max_.z, v.z)};
            const uint32_t n = normal.empty() ? kNoNormal : octahedral(to_board(sum(nx, normal[i * 3], ny, normal[i * 3 + 1], nz, normal[i * 3 + 2])));
            vertices_.push_back({v, n, uv.empty() ? Vec2{} : Vec2{uv[i * 2], uv[i * 2 + 1]}, material});
        }
        std::vector<uint32_t>& into = p.material && p.material->alpha_mode != cgltf_alpha_mode_opaque ? see_through_ : solid_;
        into.reserve(into.size() + indices.size());
        for (const uint32_t i : indices) into.push_back(first + i);
    }
}

Made Maker::done() {
    Made made;
    if (lacks_picture_) made.problem = kElsewhere;
    else if (solid_.empty() && see_through_.empty()) made.problem = "has no triangles";
    if (!made.problem.empty()) return made;
    made.pictures = render::pack_model_pictures(pictures_);
    for (const Shown& s : shown_) {
        const render::ModelPicture& p = pictures_[s.picture];
        const float place[4] = {float(p.x), float(p.y), float(p.width), float(p.height)};
        std::copy_n(place, 4, materials_[s.material].pictures[s.slot]);
    }
    const auto add = [&](const auto& values) {
        const std::span<const std::byte> bytes = std::as_bytes(std::span(values));
        made.mesh.insert(made.mesh.end(), bytes.begin(), bytes.end());
        return uint32_t(made.mesh.size() / sizeof(uint32_t));
    };
    Head head;
    made.mesh.reserve(sizeof(head) + (solid_.size() + see_through_.size()) * sizeof(uint32_t) + materials_.size() * sizeof(Material) + vertices_.size() * sizeof(Vertex) + kWhole);
    made.mesh.resize(sizeof(head));
    head.solid.first = kIndices;
    head.solid.indices = uint32_t(solid_.size());
    head.see_through.first = add(solid_);
    head.see_through.indices = uint32_t(see_through_.size());
    head.materials = add(see_through_);
    head.vertices = add(materials_);
    head.reach = {std::max(-min_.x, max_.x), std::max(-min_.y, max_.y), std::max(-min_.z, max_.z)};
    add(vertices_);
    made.mesh.resize((made.mesh.size() + kWhole - 1) / kWhole * kWhole);
    std::memcpy(made.mesh.data(), &head, sizeof(head));
    made.model.mesh = content_hash(made.mesh.data(), made.mesh.size());
    made.model.pictures = content_hash(made.pictures.data(), made.pictures.size());
    made.model.bmin = min_;
    made.model.bmax = max_;
    made.model.meshes = uint32_t(gl_.meshes_count);
    made.model.triangles = uint32_t((solid_.size() + see_through_.size()) / 3);
    return made;
}

// What keeps a file that parsed from being read, or empty.
std::string problem_of(cgltf_data& gl, size_t size) {
    for (cgltf_size i = 0; i < gl.extensions_required_count; ++i)
        if (const std::string needed = gl.extensions_required[i]; needed.find("compression") != needed.npos) return "needs " + needed + ", which can't be read here";
    if (std::any_of(gl.buffers, gl.buffers + gl.buffers_count, [](const cgltf_buffer& b) { return lies_elsewhere(b.uri); })) return kElsewhere;
    // cgltf_validate multiplies these without a look at how large they are.
    const auto fits = [&](const cgltf_accessor& a) { return a.count <= size && a.stride <= size && a.sparse.count <= size; };
    const cgltf_options options{};
    const bool sound = std::all_of(gl.accessors, gl.accessors + gl.accessors_count, fits) && cgltf_load_buffers(&options, &gl, nullptr) == cgltf_result_success &&
                       cgltf_validate(&gl) == cgltf_result_success;
    return sound ? "" : kUnreadable;
}

} // namespace

Made make(std::span<const std::byte> file) {
    const cgltf_options options{};
    cgltf_data* parsed = nullptr;
    const bool is_gltf = cgltf_parse(&options, file.data(), file.size(), &parsed) == cgltf_result_success;
    const Gltf gl(parsed);
    Made failed;
    failed.problem = is_gltf ? problem_of(*gl, file.size()) : kUnreadable;
    if (!failed.problem.empty()) return failed;
    Maker maker(*gl);
    for (cgltf_size i = 0; i < gl->nodes_count; ++i)
        if (gl->nodes[i].mesh) maker.take(gl->nodes[i]);
    return maker.done();
}

bool whole(std::span<const std::byte> mesh) {
    Head head;
    if (mesh.size() < sizeof(head) || mesh.size() % kWhole) return false;
    std::memcpy(&head, mesh.data(), sizeof(head));
    const uint64_t indices = uint64_t(head.solid.indices) + head.see_through.indices, words = mesh.size() / sizeof(uint32_t);
    const IndexedDraw solid{head.solid.indices, 1, kIndices}, see_through{head.see_through.indices, 1, kIndices + head.solid.indices};
    if (head.solid != solid || head.see_through != see_through || head.materials != kIndices + indices) return false;
    if (head.vertices < head.materials || head.vertices > words) return false;
    const size_t materials = (head.vertices - head.materials) * sizeof(uint32_t) / sizeof(Material);
    const size_t vertices = (words - head.vertices) * sizeof(uint32_t) / sizeof(Vertex);
    if (head.vertices != head.materials + materials * sizeof(Material) / sizeof(uint32_t)) return false;
    const auto word = [&](size_t at) {
        uint32_t value;
        std::memcpy(&value, mesh.data() + at * sizeof(value), sizeof(value));
        return value;
    };
    for (size_t i = 0; i < indices; ++i)
        if (word(kIndices + i) >= vertices) return false;
    for (size_t i = 0; i < vertices; ++i)
        if (word(head.vertices + (i * sizeof(Vertex) + offsetof(Vertex, material)) / sizeof(uint32_t)) >= materials) return false;
    return true;
}

} // namespace dv::model
