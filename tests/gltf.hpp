#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "davinci/base.hpp"

// Small binary glTF files for tests, as an exporter writes them.
namespace gltf {

struct Part {
    std::vector<dv::Vec3> at;
    std::vector<uint32_t> indices;
    std::vector<dv::Vec3> normals;
    std::vector<dv::Vec2> uv;
    // Its glTF material, and more of its node, as JSON; empty for none.
    std::string material, node;
};

// A rectangle whose front looks at the viewer, y up as in glTF, with its picture upright.
inline Part rectangle(dv::Vec2 min, dv::Vec2 max, float z, std::string material = {}) {
    Part p;
    p.at = {{min.x, min.y, z}, {max.x, min.y, z}, {max.x, max.y, z}, {min.x, max.y, z}};
    p.uv = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
    p.indices = {0, 1, 2, 0, 2, 3};
    p.material = std::move(material);
    return p;
}

inline std::string colour(const char* rgba, const char* more = "") {
    return std::string(R"({"pbrMetallicRoughness":{"metallicFactor":0,"baseColorFactor":[)") + rgba + "]" + "}" + more + "}";
}

// A ball of few triangles, with the normals of a round one unless it is to have none.
inline Part ball(dv::Vec3 middle, float radius, bool normals, std::string material) {
    constexpr uint32_t kAround = 16, kDown = 8;
    Part p;
    for (uint32_t y = 0; y <= kDown; ++y)
        for (uint32_t x = 0; x <= kAround; ++x) {
            const float around = float(x) / kAround * 6.2831853f, down = float(y) / kDown * 3.1415927f;
            const dv::Vec3 n{std::sin(down) * std::cos(around), std::cos(down), -std::sin(down) * std::sin(around)};
            p.at.push_back({middle.x + n.x * radius, middle.y + n.y * radius, middle.z + n.z * radius});
            if (normals) p.normals.push_back(n);
        }
    for (uint32_t y = 0; y < kDown; ++y)
        for (uint32_t x = 0; x < kAround; ++x) {
            const uint32_t at = y * (kAround + 1) + x;
            for (const uint32_t i : {at, at + kAround + 1, at + kAround + 2, at, at + kAround + 2, at + 1}) p.indices.push_back(i);
        }
    p.material = std::move(material);
    return p;
}

// The parts, each a mesh of a node of its own, and the PNGs or JPEGs that materials name by their number.
inline std::vector<std::byte> glb(const std::vector<Part>& parts, const std::vector<std::vector<unsigned char>>& pictures = {}, const std::string& top = {}) {
    std::vector<std::byte> bin;
    std::string views, accessors, materials, meshes, nodes, images, textures;
    int nviews = 0, naccessors = 0, nmaterials = 0;
    const auto append = [](std::string& list, const std::string& item) { list += (list.empty() ? "" : ",") + item; };
    const auto view = [&](const void* data, size_t n) {
        append(views, R"({"buffer":0,"byteOffset":)" + std::to_string(bin.size()) + R"(,"byteLength":)" + std::to_string(n) + "}");
        const auto* from = static_cast<const std::byte*>(data);
        bin.insert(bin.end(), from, from + n);
        bin.resize((bin.size() + 3) / 4 * 4);
        return nviews++;
    };
    const auto accessor = [&](const auto& values, const char* type, int component, const std::string& more = {}) {
        const int at = view(values.data(), values.size() * sizeof(values[0]));
        append(accessors, R"({"bufferView":)" + std::to_string(at) + R"(,"componentType":)" + std::to_string(component) + R"(,"count":)" +
                              std::to_string(values.size()) + R"(,"type":")" + type + "\"" + more + "}");
        return std::to_string(naccessors++);
    };
    constexpr int kFloat = 5126, kUint = 5125;
    for (const Part& p : parts) {
        dv::Vec3 lo = p.at.front(), hi = lo;
        for (const dv::Vec3& v : p.at) {
            lo = {std::min(lo.x, v.x), std::min(lo.y, v.y), std::min(lo.z, v.z)};
            hi = {std::max(hi.x, v.x), std::max(hi.y, v.y), std::max(hi.z, v.z)};
        }
        const auto three = [](dv::Vec3 v) { return "[" + std::to_string(v.x) + "," + std::to_string(v.y) + "," + std::to_string(v.z) + "]"; };
        std::string mesh = R"({"primitives":[{"attributes":{"POSITION":)" + accessor(p.at, "VEC3", kFloat, ",\"min\":" + three(lo) + ",\"max\":" + three(hi));
        if (!p.normals.empty()) mesh += ",\"NORMAL\":" + accessor(p.normals, "VEC3", kFloat);
        if (!p.uv.empty()) mesh += ",\"TEXCOORD_0\":" + accessor(p.uv, "VEC2", kFloat);
        mesh += "}";
        if (!p.indices.empty()) mesh += ",\"indices\":" + accessor(p.indices, "SCALAR", kUint);
        if (!p.material.empty()) {
            append(materials, p.material);
            mesh += ",\"material\":" + std::to_string(nmaterials++);
        }
        append(meshes, mesh + "}]}");
        append(nodes, "{" + (p.node.empty() ? "" : p.node + ",") + R"("mesh":)" + std::to_string(&p - parts.data()) + "}");
    }
    for (size_t i = 0; i < pictures.size(); ++i) {
        append(images, R"({"mimeType":"image/png","bufferView":)" + std::to_string(view(pictures[i].data(), pictures[i].size())) + "}");
        append(textures, R"({"source":)" + std::to_string(i) + "}");
    }
    std::string json = R"({"asset":{"version":"2.0"},"buffers":[{"byteLength":)" + std::to_string(bin.size()) + "}]" + top;
    for (const auto& [name, list] : std::map<std::string, std::string>{{"bufferViews", views}, {"accessors", accessors}, {"materials", materials}, {"meshes", meshes},
                                                                       {"nodes", nodes}, {"images", images}, {"textures", textures}})
        if (!list.empty()) json += ",\"" + name + "\":[" + list + "]";
    json += "}";
    json.resize((json.size() + 3) / 4 * 4, ' ');

    std::vector<std::byte> out;
    const auto word = [&](uint32_t v) {
        const auto* from = reinterpret_cast<const std::byte*>(&v);
        out.insert(out.end(), from, from + sizeof(v));
    };
    constexpr uint32_t kGlb = 0x46546C67, kJson = 0x4E4F534A, kBin = 0x004E4942;
    out.reserve(28 + json.size() + bin.size());
    word(kGlb), word(2), word(uint32_t(28 + json.size() + bin.size()));
    word(uint32_t(json.size())), word(kJson);
    const std::span<const std::byte> text = std::as_bytes(std::span(json));
    out.insert(out.end(), text.begin(), text.end());
    word(uint32_t(bin.size())), word(kBin);
    out.insert(out.end(), bin.begin(), bin.end());
    return out;
}

// A field of hills with about this many triangles, as wide and deep as `size`, facing the viewer.
inline std::vector<std::byte> hills(uint32_t triangles, float size) {
    uint32_t side = 1;
    while (2 * side * side < triangles) ++side;
    Part p;
    p.at.reserve(size_t(side + 1) * (side + 1));
    p.indices.reserve(size_t(side) * side * 6);
    for (uint32_t y = 0; y <= side; ++y)
        for (uint32_t x = 0; x <= side; ++x) {
            const float u = float(x) / float(side), v = float(y) / float(side), u2 = u * (1 - u), v2 = v * (1 - v);
            p.at.push_back({(u - 0.5f) * size, (v - 0.5f) * size, u2 * v2 * size + float((x ^ y) & 1) * size * 0.0005f});
            p.normals.push_back({(u - 0.5f) * v2 * 4, (v - 0.5f) * u2 * 4, 1});
        }
    for (uint32_t y = 0; y < side; ++y)
        for (uint32_t x = 0; x < side; ++x) {
            const uint32_t at = y * (side + 1) + x;
            for (const uint32_t i : {at, at + 1, at + side + 2, at, at + side + 2, at + side + 1}) p.indices.push_back(i);
        }
    p.material = colour("0.8,0.4,0.1,1");
    return glb({p});
}

} // namespace gltf
