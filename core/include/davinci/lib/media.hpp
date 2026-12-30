#pragma once
#include <span>
#include <string>
#include <vector>

#include "davinci/framework.hpp"

// Images, 3D models and video: the encoded file is a payload; decoding for drawing belongs to each device's renderer.
namespace dv::image {

struct Image {
    Hash128 encoded;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t channels = 0;
    uint32_t pad = 0;
};

void register_types(World& w);
// From any format stb_image reads. Returns no element if the bytes are not an image.
Id create(World& w, const void* data, size_t n, const Placement& at = {}, Id parent = {});
// Straight-alpha RGBA8 pixels in the file's own colour space.
bool decode_rgba(std::span<const std::byte> encoded, std::vector<uint8_t>& rgba, uint32_t& width, uint32_t& height);
// Its pixel size, one point per pixel.
bool bounds(World& w, Id id, Bounds& out);

} // namespace dv::image

namespace dv::model {

// The machine that made the model reads its file, beside its steps; the others get what it made of it, and never the file.
struct Model {
    Hash128 file;
    // The file that the rest is made of: none at first, and the one before until another is read.
    Hash128 made_of;
    // Its triangles and materials, and their pictures, as shaders/model.slang reads them.
    Hash128 mesh, pictures;
    Vec3 bmin, bmax;
    uint32_t meshes = 0;
    uint32_t triangles = 0;
};

// How each reason begins that goes once the model has a file that can be drawn.
inline constexpr const char* kItsFile = "its file ";
// Says on an entity, once, why its file can't be drawn, in words that begin so; empty ones take that away. A reason of another kind stays.
void tell_of_file(World& w, Id id, const std::string& why);

void register_types(World& w);
// From a glTF file that has all in one (.glb, or embedded), upright and with its front to the viewer, a unit of it one point; no entity when its bytes are no glTF.
Id create(World& w, const void* data, size_t n, const Placement& at = {}, Id parent = {});
// The box around its meshes; false while it has none. On the machine that made the model this also asks for its file to be read.
bool bounds(World& w, Id id, Bounds& out);

} // namespace dv::model

namespace dv::video {

// Playback runs from `anchor_position` seconds at `anchor_step`, at `rate`, with the board stepping `anchor_hz` times a second.
struct Video {
    Hash128 source;
    // As it is shown, upright; these and `duration`, in seconds, are 0 for a file that can't be read. Code that puts another file in `source` writes them too.
    uint32_t width = 0;
    uint32_t height = 0;
    double duration = 0;
    double anchor_position = 0;
    uint64_t anchor_step = 0;
    // Changed with rate(), play() and loop(), as all three count from the anchor.
    float rate = 1;
    uint32_t playing = 0;
    uint32_t loop = 0;
    float anchor_hz = 0;
};

// How big one shows whose file says no size.
inline constexpr Vec2 kUnknownSize{320, 180};

void register_types(World& w);
// Installs "dv.video.clock": stops videos in this machine's tree at their end, re-anchors them when the step rate changes.
void install(World& w);
// From an MP4 or MOV file with H.264 or HEVC. Any other bytes make an entity too, whose RenderFailure says why it can't play.
Id create(World& w, const void* data, size_t n, const Placement& at = {}, Id parent = {});
// Its size in pixels, one point per pixel.
bool bounds(World& w, Id id, Bounds& out);
// Seconds into the video at the current step; one that loops begins again by itself.
double position(World& w, Id id);
// The same with the board at this step, which may be between two.
double position(World& w, Id id, double step);
// One that has ended plays from its start.
void play(World& w, Id id, bool on);
void seek(World& w, Id id, double seconds);
// These two go on from where the video is.
void loop(World& w, Id id, bool on);
void rate(World& w, Id id, float to);

} // namespace dv::video

namespace dv::life {

enum class Action : uint32_t { Delete = 0 };

// The element goes away once the board reaches `expires_step`; the machine whose tree holds it carries that out.
struct Lifetime {
    uint64_t expires_step = 0;
    Action action = Action::Delete;
    uint32_t pad = 0;
};

void register_types(World& w);

} // namespace dv::life

DV_FIELDS(dv::image::Image, encoded, width, height, channels, pad)
DV_FIELDS(dv::model::Model, file, made_of, mesh, pictures, bmin, bmax, meshes, triangles)
DV_FIELDS(dv::video::Video, source, width, height, duration, anchor_position, anchor_step, rate, playing, loop, anchor_hz)
DV_FIELDS(dv::life::Lifetime, expires_step, action, pad)
DV_SPARSE(dv::life::Lifetime)
