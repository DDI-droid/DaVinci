#pragma once
#include <cstddef>
#include <span>
#include <vector>

#include "davinci/framework.hpp"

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

// One pen sample: points relative to the stroke's placement, pressure 0..1 (negative when the pen has none),
// milliseconds since the stroke began, and the pen's altitude, azimuth and roll in radians when it reports them.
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

// The packed encoding samples and outline points share. Each field is quantized (positions to a step set per
// stream, pressure 1/1024, time 0.01 ms, angles 1/2048 rad), predicted from the one or two values before it in
// its lane, and the residuals are bit-packed in blocks of up to 16; added blocks leave the old bytes a prefix.
namespace pack {

constexpr uint32_t kFields = 7;
constexpr uint32_t kBlock = 16;
constexpr uint32_t kLanes = 4;

enum Field : uint8_t { kX = 1, kY = 2, kPressure = 4, kTime = 8, kAltitude = 16, kAzimuth = 32, kRoll = 64 };
constexpr uint8_t kPoint = kX | kY;
constexpr uint8_t kPen = kX | kY | kPressure | kTime;

// The step positions are kept to: 1/64 point at the zoom the stroke is drawn at.
float position_step(float zoom);
// The step each field is kept to.
float step_of(uint32_t field, float position);

// One lane's last two values of each field, quantized.
struct Lane {
    int64_t last[kFields][2] = {};
    uint64_t count = 0;
};

// A stream's fields and position step, its lanes, and the record written last in any lane.
struct State {
    uint8_t fields = kPoint;
    uint8_t pad[3] = {};
    float position = 1.f / 64;
    int64_t prev[kFields] = {};
    Lane lanes[kLanes];
};

using Lanes = std::vector<Sample>[kLanes];

// Starts a stream: its header, then blocks.
void begin(std::vector<std::byte>& out, State& s);
// Appends records to one lane, in blocks of kBlock and a last shorter one.
void append(std::vector<std::byte>& out, State& s, uint32_t lane, std::span<const Sample> records);
// Reads a whole stream into its lanes, and where its encoder stood after it; false if the bytes are not one.
bool unpack(std::span<const std::byte> in, Lanes& lanes, State* end = nullptr);
// A record as a stream keeps it: each field it holds rounded to its step, the others at their defaults.
Sample kept(const Sample& record, const State& s);

} // namespace pack

// The outline is relative to the element's placement: sealed blocks while drawn, the whole polygon once complete.
struct Stroke {
    Hash128 outline;
    uint32_t noutline = 0;
    uint32_t complete = 0;
    Brush brush;
};

// The stroke's pen samples, packed; saved on the node and fetched by viewers only when code asks.
struct Samples {
    Hash128 packed;
    uint32_t count = 0;
    uint32_t pad = 0;
};

constexpr uint32_t kEndBytes = 2048;

// The outline points of a stroke being drawn that are not in sealed blocks, packed; unused bytes are zero.
struct Unsettled {
    uint32_t left = 0;
    uint32_t right = 0;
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
    pack::State packer;
    Sample pts[kPending];
};

void register_types(World& w);
// Installs "dv.ink.shape": shapes strokes drawn here and finishes unfinished ones this device owns. Replaceable per board.
void install(World& w);

// A finished stroke from its samples.
Id create(World& w, std::span<const Sample> samples, const Brush& brush, const Pen& pen = {}, const Placement& at = {}, Id parent = {});
// A stroke drawn live: begin, add samples as they arrive, end. The shaping system does the rest each step.
Id begin(World& w, const Brush& brush, const Pen& pen = {}, const Placement& at = {}, Id parent = {});
void add(World& w, Id stroke, std::span<const Sample> samples);
void end(World& w, Id stroke);

// The outline to draw: the newest outline payload held, then the unsettled end while drawn. Never reshapes.
std::vector<Vec2> outline(World& w, Id stroke);
// The box around the outline held here, never asking a peer; false while the stroke's own outline is not here.
bool bounds(World& w, Id stroke, Bounds& out);
// The stroke's pen samples once held; asking fetches them, so they may arrive a few steps later.
std::vector<Sample> samples(World& w, Id stroke);

} // namespace dv::ink

DV_FIELDS(dv::ink::Brush, size, thinning, smoothing, streamline, color, simulate_pressure, pad)
DV_FIELDS(dv::ink::Stroke, outline, noutline, complete, brush)
DV_DELIVERY(dv::ink::Stroke, ::dv::Delivery::Pushed, outline)
DV_FIELDS(dv::ink::Samples, packed, count, pad)
DV_DELIVERY(dv::ink::Samples, ::dv::Delivery::OnRequest, packed)
DV_SPARSE(dv::ink::Samples)
DV_FIELDS(dv::ink::Unsettled, left, right, size, pad, bytes)
DV_SPARSE(dv::ink::Unsettled)
DV_TAG(dv::ink::Unfinished)
DV_SPARSE(dv::ink::Unfinished)
DV_FIELDS(dv::ink::Input, count, ending, shaped, reported, shaped_step, packer, pts)
DV_SPARSE(dv::ink::Input)
