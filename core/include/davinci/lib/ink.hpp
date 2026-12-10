#pragma once
#include <cstddef>
#include <span>
#include <vector>

#include "davinci/framework.hpp"
#include "davinci/packed.hpp"

// Ink: shaped once by the device that draws it; settled outline points are final and sync as they settle.
namespace dv::ink {

struct Brush {
    float size = 4;
    float thinning = 0.5f;
    float smoothing = 0.5f;
    float streamline = 0.5f;
    Vec4 color{0, 0, 0, 1};
    uint32_t simulate_pressure = 0;
    uint32_t pad = 0;
};

// One pen sample, relative to the stroke's placement; pressure below 0 without a sensor, t in ms.
struct Sample {
    float x = 0, y = 0;
    float pressure = -1;
    float t = 0;
    float altitude = 0, azimuth = 0, roll = 0;
};

// What a pen reports besides position, pressure and time, and the zoom its stroke is drawn at.
struct Pen {
    float zoom = 1;
    bool tilt = false;
    bool roll = false;
};

// Sample fields as packed streams name them, one bit each.
enum SampleField : uint8_t { kX = 1, kY = 2, kPressure = 4, kTime = 8, kAltitude = 16, kAzimuth = 32, kRoll = 64 };
constexpr uint8_t kPenFields = kX | kY | kPressure | kTime;
constexpr uint8_t kPointFields = kX | kY;

// Steps: positions per stream, pressure 1/1024, time 0.01 ms, angles 1/2048 rad.
const packed::Schema& sample_schema();
const packed::Schema& point_schema();
// The position step: 1/64 point at the zoom drawn at, within what a stream carries.
float position_step(float zoom);

// A stroke: its outline and pen samples as payloads, and its brush.
struct Stroke {
    // Relative to the placement: sealed blocks while drawn, the polygon once complete.
    Hash128 outline;
    // Packed pen samples, kept on the node and fetched only when code asks.
    Hash128 samples;
    uint32_t noutline = 0;
    uint32_t nsamples = 0;
    uint32_t complete = 0;
    uint32_t pad = 0;
    Brush brush;
};

constexpr uint32_t kEndBytes = 2048;

// The unsealed outline points of a stroke being drawn, packed after the sealed counts they follow.
struct Unsettled {
    uint32_t follows[packed::kLanes] = {};
    uint32_t size = 0;
    uint32_t pad = 0;
    uint8_t bytes[kEndBytes] = {};
};

// Marks a stroke until it is finished, so an unfinished one is found again after a restart.
struct Unfinished {};

constexpr uint32_t kPending = 256;

// Pen samples of a stroke being drawn here that are not sealed yet; local to the drawing device, not saved.
struct Input {
    uint32_t count = 0;
    uint32_t ending = 0;
    uint32_t shaped = 0;
    uint32_t reported = 0;
    uint64_t shaped_step = 0;
    packed::State packer;
    Sample pts[kPending];
};

void register_types(World& w);
// Installs "dv.ink.shape", replaceable per board: shapes and finishes this device's strokes.
void install(World& w);

// A finished stroke from its samples.
Id create(World& w, std::span<const Sample> samples, const Brush& brush, const Pen& pen = {}, const Placement& at = {}, Id parent = {});
// A stroke drawn live: begin, add samples as they arrive, end. The shaping system does the rest each step.
Id begin(World& w, const Brush& brush, const Pen& pen = {}, const Placement& at = {}, Id parent = {});
void add(World& w, Id stroke, std::span<const Sample> samples);
void end(World& w, Id stroke);

// A partial erase in the stroke's own space: reshaped from its pen samples into the pieces outside the capsule
// around from..to, the first keeping its element, or destroyed when nothing is left; false while not finished or its samples are not here.
bool cut(World& w, Id stroke, Vec2 from, Vec2 to, float radius);

// A late settled pen value for sample `index` of a stroke being drawn here, its position and time unchanged:
// the unsettled end is reshaped from it; false once the sample is sealed, since sealed ink is final.
bool settle_sample(World& w, Id stroke, uint32_t index, float pressure, float altitude, float azimuth, float roll);

// The outline to draw: the newest outline payload held, then the unsettled end while drawn. Never reshapes.
std::vector<Vec2> outline(World& w, Id stroke);
// The box around the outline held here, never asking a peer; false while the stroke's own outline is not here.
bool bounds(World& w, Id stroke, Bounds& out);
// The stroke's pen samples once held; asking fetches them, so they may arrive a few steps later.
std::vector<Sample> samples(World& w, Id stroke);

} // namespace dv::ink

DV_FIELDS(dv::ink::Brush, size, thinning, smoothing, streamline, color, simulate_pressure, pad)
DV_FIELDS(dv::ink::Stroke, outline, samples, noutline, nsamples, complete, pad, brush)
DV_DELIVERIES(dv::ink::Stroke, outline, Pushed, samples, OnRequest)
DV_FIELDS(dv::ink::Unsettled, follows, size, pad, bytes)
DV_SPARSE(dv::ink::Unsettled)
DV_TAG(dv::ink::Unfinished)
DV_SPARSE(dv::ink::Unfinished)
DV_FIELDS(dv::ink::Input, count, ending, shaped, reported, shaped_step, packer, pts)
DV_SPARSE(dv::ink::Input)
