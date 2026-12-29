#include "davinci/lib/media.hpp"
#include "davinci/lib/loader.hpp"
#include "davinci/lib/machines.hpp"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <memory>
#include <string_view>

#include "cgltf.h"
#include "davinci/payloads.hpp"
#include "stb_image.h"

namespace dv::image {

void register_types(World& w) { w.component<Image>(Storage::Table); }

Id create(World& w, const void* data, size_t n, const Placement& at, Id parent) {
    int iw = 0, ih = 0, comp = 0;
    if (!stbi_info_from_memory(static_cast<const stbi_uc*>(data), int(n), &iw, &ih, &comp)) return Id{};
    return w.create(parent, at, Image{w.payloads().put(data, n, w.step_number()), uint32_t(iw), uint32_t(ih), uint32_t(comp), 0});
}

bool bounds(World& w, Id id, Bounds& out) {
    const Image* im = w.get<Image>(id);
    if (!im) return false;
    out = Bounds{{0, 0, 0}, {float(im->width), float(im->height), 0}};
    return true;
}

bool decode_rgba(std::span<const std::byte> encoded, std::vector<uint8_t>& rgba, uint32_t& width, uint32_t& height) {
    int iw = 0, ih = 0, comp = 0;
    stbi_uc* px = stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(encoded.data()), int(encoded.size()), &iw, &ih, &comp, 4);
    if (!px) return false;
    rgba.assign(px, px + size_t(iw) * size_t(ih) * 4);
    stbi_image_free(px);
    width = uint32_t(iw);
    height = uint32_t(ih);
    return true;
}

} // namespace dv::image

namespace dv::model {

void register_types(World& w) { w.component<Model>(Storage::Table); }

namespace {

// A binary glTF names itself in its first bytes; any other is one JSON object.
bool begins_like_gltf(std::string_view file) {
    const size_t at = file.find_first_not_of(" \t\r\n");
    return file.starts_with("glTF") || (at != file.npos && file[at] == '{');
}

// Bounds are the position ranges of every mesh, placed by its node's world transform.
bool read(std::span<const std::byte> file, Model& out) {
    cgltf_options opts{};
    cgltf_data* gl = nullptr;
    if (cgltf_parse(&opts, file.data(), file.size(), &gl) != cgltf_result_success) return false;
    if (cgltf_load_buffers(&opts, gl, nullptr) != cgltf_result_success) {
        cgltf_free(gl);
        return false;
    }
    Vec3 lo{FLT_MAX, FLT_MAX, FLT_MAX}, hi{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    uint32_t tris = 0;
    for (cgltf_size i = 0; i < gl->nodes_count; ++i) {
        cgltf_node* node = &gl->nodes[i];
        if (!node->mesh) continue;
        float m[16];
        cgltf_node_transform_world(node, m);
        for (cgltf_size k = 0; k < node->mesh->primitives_count; ++k) {
            cgltf_primitive& prim = node->mesh->primitives[k];
            if (prim.indices) tris += uint32_t(prim.indices->count / 3);
            for (cgltf_size a = 0; a < prim.attributes_count; ++a) {
                cgltf_attribute& attr = prim.attributes[a];
                if (attr.type != cgltf_attribute_type_position || !attr.data->has_min || !attr.data->has_max) continue;
                if (!prim.indices) tris += uint32_t(attr.data->count / 3);
                for (int c = 0; c < 8; ++c) {
                    float v[3] = {c & 1 ? attr.data->max[0] : attr.data->min[0], c & 2 ? attr.data->max[1] : attr.data->min[1],
                                  c & 4 ? attr.data->max[2] : attr.data->min[2]};
                    float x = m[0] * v[0] + m[4] * v[1] + m[8] * v[2] + m[12];
                    float y = m[1] * v[0] + m[5] * v[1] + m[9] * v[2] + m[13];
                    float z = m[2] * v[0] + m[6] * v[1] + m[10] * v[2] + m[14];
                    lo = {std::min(lo.x, x), std::min(lo.y, y), std::min(lo.z, z)};
                    hi = {std::max(hi.x, x), std::max(hi.y, y), std::max(hi.z, z)};
                }
            }
        }
    }
    if (lo.x > hi.x) lo = hi = Vec3{};
    out.bmin = lo;
    out.bmax = hi;
    out.meshes = uint32_t(gl->meshes_count);
    out.triangles = tris;
    cgltf_free(gl);
    return true;
}

// Fills in every model of this world's own tree that shows the file.
void fill_in(World& w, const Model& read) {
    std::vector<Id> shown;
    w.query<const Model>().each([&](Id id, const Model& m) {
        if (m.file == read.file && !m.meshes && machines::in_own_tree(w, id)) shown.push_back(id);
    });
    if (!shown.empty() && !read.meshes)
        return w.report("model: file %016llx%016llx can't be read, or has no meshes", (unsigned long long)read.file.hi, (unsigned long long)read.file.lo);
    for (Id id : shown) w.set(id, read);
}

} // namespace

Id create(World& w, const void* data, size_t n, const Placement& at, Id parent) {
    if (!begins_like_gltf({static_cast<const char*>(data), n})) return Id{};
    Model m;
    m.file = w.payloads().put(data, n, w.step_number());
    return w.create(parent, at, m);
}

bool bounds(World& w, Id id, Bounds& out) {
    const Model* m = w.get<Model>(id);
    if (!m) return false;
    if (m->meshes) {
        out = Bounds{m->bmin, m->bmax};
        return true;
    }
    Payloads& payloads = w.payloads();
    if (!machines::in_own_tree(w, id) || !payloads.loader || !payloads.fetch(m->file, w.step_number())) return false;
    payloads.loader->compute(m->file, id, [file = m->file, bytes = payloads.share(m->file)]() -> Loader::Done {
        Model made;
        read(*bytes, made);
        made.file = file;
        return {[made](World& w) { fill_in(w, made); }, 0};
    });
    return false;
}

} // namespace dv::model

namespace dv::video {

namespace {

double step_rate(World& w) { return dv::steps_per_second(w); }

} // namespace

void register_types(World& w) { w.component<Video>(Storage::Table); }

void install(World& w) {
    if (w.in_library("dv.video.clock")) return;
    w.system("dv.video.clock", [](World& w) {
        double hz = step_rate(w);
        std::vector<Id> due;
        w.query<const Video>().each([&](Id id, const Video& v) {
            if (!v.playing || !machines::in_own_tree(w, id)) return;
            if (v.anchor_hz != float(hz) || (v.duration > 0 && position(w, id) >= v.duration)) due.push_back(id);
        });
        for (Id id : due) {
            Video v = *w.get<Video>(id);
            double pos = position(w, id);
            v.anchor_step = w.board_step();
            v.anchor_hz = float(hz);
            v.anchor_position = pos;
            if (v.duration > 0 && pos >= v.duration) {
                v.anchor_position = v.loop ? std::fmod(pos - v.duration, v.duration) : v.duration;
                v.playing = v.loop;
            }
            w.set(id, v);
        }
    });
}

Id create(World& w, const void* data, size_t n, const Placement& at, Id parent) {
    Video v;
    v.source = w.payloads().put(data, n, w.step_number());
    v.anchor_step = w.board_step();
    v.anchor_hz = float(step_rate(w));
    return w.create(parent, at, v);
}

double position(World& w, Id id) {
    const Video* v = w.get<Video>(id);
    if (!v) return 0;
    if (!v->playing) return v->anchor_position;
    double hz = v->anchor_hz > 0 ? v->anchor_hz : step_rate(w);
    return v->anchor_position + double(int64_t(w.board_step() - v->anchor_step)) * v->rate / hz;
}

void play(World& w, Id id, bool on) {
    const Video* cur = w.get<Video>(id);
    if (!cur || bool(cur->playing) == on) return;
    Video v = *cur;
    v.anchor_position = position(w, id);
    v.anchor_step = w.board_step();
    v.anchor_hz = float(step_rate(w));
    v.playing = on;
    w.set(id, v);
}

void seek(World& w, Id id, double seconds) {
    const Video* cur = w.get<Video>(id);
    if (!cur) return;
    Video v = *cur;
    v.anchor_position = seconds;
    v.anchor_step = w.board_step();
    v.anchor_hz = float(step_rate(w));
    w.set(id, v);
}

} // namespace dv::video

namespace dv::life {

void register_types(World& w) { w.component<Lifetime>(Storage::Sparse); }

} // namespace dv::life
