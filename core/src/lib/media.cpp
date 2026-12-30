#include "davinci/lib/media.hpp"
#include "davinci/lib/loader.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/video_file.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <string_view>

#include "davinci/payloads.hpp"
#include "davinci/render/description.hpp"
#include "model_mesh.hpp"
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

// The models that wait for what this file makes, on the machine that made them and so reads it for them.
std::vector<Id> waiting_for(World& w, Hash128 file) {
    std::vector<Id> out;
    w.query<const Model>().each([&](Id id, const Model& m) {
        if (m.file == file && m.made_of != file && id.device() == w.device()) out.push_back(id);
    });
    return out;
}

// Why they can't be drawn by it, said on each of them and once in the log.
void tell(World& w, Hash128 file, const std::string& problem) {
    const std::vector<Id> ids = waiting_for(w, file);
    const std::string why = kItsFile + problem;
    if (!ids.empty()) w.report("model: file %016llx%016llx can't be drawn: %s", (unsigned long long)file.hi, (unsigned long long)file.lo, why.c_str());
    RenderFailure failure;
    std::strncpy(failure.why, why.c_str(), sizeof(failure.why) - 1);
    for (const Id id : ids) w.set(id, failure);
}

void show(World& w, Hash128 file, const Model& made) {
    for (const Id id : waiting_for(w, file)) {
        w.set(id, made);
        tell_of_file(w, id, {});
    }
}

// The step only takes memory for what was made and a thread fills it, so none copies a big mesh.
void keep(World& w, Id id, Hash128 file, const std::shared_ptr<Made>& made) {
    if (!made->problem.empty()) return tell(w, file, made->problem);
    struct Memory {
        Payloads::NewBytes mesh, pictures;
    };
    const auto memory = std::make_shared<Memory>();
    memory->mesh = w.payloads().new_bytes(made->mesh.size());
    memory->pictures = w.payloads().new_bytes(made->pictures.size());
    if (!memory->mesh || !memory->pictures) return tell(w, file, "takes more memory than there is");
    w.payloads().loader->compute(file, id, [made, memory, file]() -> Loader::Done {
        const std::vector<std::byte> mesh = std::move(made->mesh), pictures = std::move(made->pictures);
        std::memcpy(memory->mesh->data(), mesh.data(), mesh.size());
        std::memcpy(memory->pictures->data(), pictures.data(), pictures.size());
        const auto finish = [made, memory, file](World& w) {
            w.payloads().put(made->model.mesh, std::move(memory->mesh), w.step_number());
            w.payloads().put(made->model.pictures, std::move(memory->pictures), w.step_number());
            made->model.file = made->model.made_of = file;
            show(w, file, made->model);
        };
        return {finish, 0};
    });
}

void read(World& w, Id id, Hash128 file) {
    Payloads& payloads = w.payloads();
    if (!payloads.loader || !payloads.fetch(file, w.step_number())) return;
    payloads.loader->compute(file, id, [file, id, bytes = payloads.share(file)]() -> Loader::Done {
        const auto made = std::make_shared<Made>();
        const auto run = [&] {
            *made = make({bytes->data(), bytes->size()});
            return true;
        };
        std::string error;
        if (!Loader::worked(run, error)) made->problem = "can't be read: " + error;
        return {[made, id, file](World& w) { keep(w, id, file, made); }, 0};
    });
}

} // namespace

void tell_of_file(World& w, Id id, const std::string& why) {
    const RenderFailure* told = w.get<RenderFailure>(id);
    if (told && (told->description || !std::string_view(told->why).starts_with(kItsFile))) return;
    if (why.empty()) {
        if (told) w.remove<RenderFailure>(id);
        return;
    }
    RenderFailure now;
    std::strncpy(now.why, why.c_str(), sizeof(now.why) - 1);
    if (!told || std::strcmp(told->why, now.why) != 0) w.set(id, now);
}

Id create(World& w, const void* data, size_t n, const Placement& at, Id parent) {
    if (!begins_like_gltf({static_cast<const char*>(data), n})) return Id{};
    Model m;
    m.file = w.payloads().put(data, n, w.step_number());
    return w.create(parent, at, m);
}

bool bounds(World& w, Id id, Bounds& out) {
    const Model* m = w.get<Model>(id);
    if (!m) return false;
    if (id.device() == w.device()) {
        if (m->made_of != m->file) read(w, id, m->file);
        else tell_of_file(w, id, {});
    }
    out = Bounds{m->bmin, m->bmax};
    return bool(m->mesh);
}

} // namespace dv::model

namespace dv::video {

namespace {

double step_rate(World& w) { return dv::steps_per_second(w); }

// Seconds inside the video: past the end one that loops goes on from its start, any other stays there.
double within(const Video& v, double seconds) {
    if (v.duration <= 0) return seconds;
    return v.loop ? seconds - v.duration * std::floor(seconds / v.duration) : std::clamp(seconds, 0.0, v.duration);
}

bool ended(const Video& v, double seconds) { return v.duration > 0 && !v.loop && seconds >= v.duration; }

void anchor(World& w, Video& v, double seconds) {
    v.anchor_position = seconds;
    v.anchor_step = w.board_step();
    v.anchor_hz = float(step_rate(w));
}

// Changes something about it that counts from here on.
template <class Change> void from_here(World& w, Id id, const Change& change) {
    const Video* cur = w.get<Video>(id);
    if (!cur) return;
    Video v = *cur;
    anchor(w, v, position(w, id));
    change(v);
    w.set(id, v);
}

RenderFailure told(World& w, Hash128 file, const std::string& problem) {
    const std::string why = model::kItsFile + problem;
    w.report("video: file %016llx%016llx can't be played: %s", (unsigned long long)file.hi, (unsigned long long)file.lo, why.c_str());
    RenderFailure out;
    std::strncpy(out.why, why.c_str(), sizeof(out.why) - 1);
    return out;
}

} // namespace

void register_types(World& w) { w.component<Video>(Storage::Table); }

void install(World& w) {
    if (w.in_library("dv.video.clock")) return;
    w.system("dv.video.clock", [](World& w) {
        const float hz = float(step_rate(w));
        std::vector<Id> due;
        w.query<const Video>().each([&](Id id, const Video& v) {
            if (v.playing && machines::in_own_tree(w, id) && (v.anchor_hz != hz || ended(v, position(w, id)))) due.push_back(id);
        });
        for (Id id : due) {
            Video v = *w.get<Video>(id);
            const double at = position(w, id);
            // The same on every iPad that shows it, whichever step it ends at there.
            if (ended(v, at)) v.anchor_position = v.duration;
            else anchor(w, v, at);
            v.playing = !ended(v, at);
            w.set(id, v);
        }
    });
}

Id create(World& w, const void* data, size_t n, const Placement& at, Id parent) {
    Video v;
    v.source = w.payloads().put(data, n, w.step_number());
    anchor(w, v, 0);
    std::string problem;
    const std::optional<File> file = read({static_cast<const std::byte*>(data), n}, problem);
    if (!file) return w.create(parent, at, v, told(w, v.source, problem));
    v.width = file->width;
    v.height = file->height;
    if (file->turns % 2) std::swap(v.width, v.height);
    v.duration = file->duration;
    return w.create(parent, at, v);
}

bool bounds(World& w, Id id, Bounds& out) {
    const Video* v = w.get<Video>(id);
    if (!v) return false;
    const Vec2 size = v->width && v->height ? Vec2{float(v->width), float(v->height)} : kUnknownSize;
    out = Bounds{{0, 0, 0}, {size.x, size.y, 0}};
    return true;
}

double position(World& w, Id id) { return position(w, id, double(w.board_step())); }

// Nothing goes on before the step it was changed in, which a frame may be behind.
double position(World& w, Id id, double step) {
    const Video* v = w.get<Video>(id);
    if (!v) return 0;
    if (!v->playing) return v->anchor_position;
    double hz = v->anchor_hz > 0 ? v->anchor_hz : step_rate(w);
    return within(*v, v->anchor_position + std::max(step - double(v->anchor_step), 0.0) * v->rate / hz);
}

void play(World& w, Id id, bool on) {
    const Video* cur = w.get<Video>(id);
    if (!cur || bool(cur->playing) == on) return;
    Video v = *cur;
    const double at = position(w, id);
    anchor(w, v, on && ended(v, at) ? 0 : at);
    v.playing = on;
    w.set(id, v);
}

void seek(World& w, Id id, double seconds) {
    const Video* cur = w.get<Video>(id);
    if (!cur) return;
    Video v = *cur;
    anchor(w, v, within(v, seconds));
    w.set(id, v);
}

void loop(World& w, Id id, bool on) {
    from_here(w, id, [&](Video& v) { v.loop = on; });
}

void rate(World& w, Id id, float to) {
    from_here(w, id, [&](Video& v) { v.rate = to; });
}

} // namespace dv::video

namespace dv::life {

void register_types(World& w) { w.component<Lifetime>(Storage::Sparse); }

} // namespace dv::life
