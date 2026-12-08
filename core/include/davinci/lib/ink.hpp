#pragma once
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

// The outline is relative to the element's placement; a payload once the stroke is complete.
struct Stroke {
    Hash128 outline;
    uint32_t noutline = 0;
    uint32_t complete = 0;
    Brush brush;
};

constexpr uint32_t kChunk = 32;

// Settled outline points of a stroke being drawn, along one side (0 left, 1 right); a child of the stroke.
struct Chunk {
    uint32_t side = 0;
    uint32_t index = 0;
    uint32_t count = 0;
    uint32_t pad = 0;
    Vec2 pts[kChunk];
};

constexpr uint32_t kTail = 512;

// The rest of a stroke being drawn: unchunked settled left, then right, then the live end with `split` points first.
struct Tail {
    uint32_t left = 0;
    uint32_t right = 0;
    uint32_t split = 0;
    uint32_t count = 0;
    Vec2 pts[kTail];
};

constexpr uint32_t kBlock = 256;

// Pen samples of a stroke being drawn that are not in a sealed block yet; local to the drawing device, not saved.
struct Input {
    uint32_t count = 0;
    uint32_t ending = 0;
    uint32_t shaped = 0;
    uint32_t reported = 0;
    uint64_t shaped_step = 0;
    Vec3 pts[kBlock];
};

constexpr uint32_t kBlocks = 64;

// Sealed pen samples, saved with the board; viewers get their payloads only on request. A full list folds into `earlier`.
struct PenBlocks {
    Hash128 earlier;
    uint64_t earlier_count = 0;
    uint32_t count = 0;
    uint32_t pad = 0;
    Hash128 blocks[kBlocks];
};

void register_types(World& w);
// Installs the shaping system, "dv.ink.shape"; code can replace it on one board.
void install(World& w);
// Finishes strokes this device was drawing when it stopped, from the samples that were saved.
void recover(World& w);

// A finished stroke from points (x, y, pressure; pressure < 0 if the pen had none).
Id create(World& w, std::span<const Vec3> points, const Brush& brush, const Placement& at = {}, Id parent = {});
// A stroke drawn live: begin, add samples as they arrive, end. The shaping system does the rest each step.
Id begin(World& w, const Brush& brush, const Placement& at = {}, Id parent = {});
void add(World& w, Id stroke, std::span<const Vec3> points);
void end(World& w, Id stroke);

// The outline to draw: the stored one when complete and held, else chunks and tail as they are. Never reshapes.
std::vector<Vec2> outline(World& w, Id stroke);

} // namespace dv::ink

DV_FIELDS(dv::ink::Brush, size, thinning, smoothing, streamline, color, simulate_pressure, pad)
DV_FIELDS(dv::ink::Stroke, outline, noutline, complete, brush)
DV_DELIVERY(dv::ink::Stroke, ::dv::Delivery::Pushed, outline)
DV_FIELDS(dv::ink::Chunk, side, index, count, pad, pts)
DV_FIELDS(dv::ink::Tail, left, right, split, count, pts)
DV_SPARSE(dv::ink::Tail)
DV_FIELDS(dv::ink::Input, count, ending, shaped, reported, shaped_step, pts)
DV_SPARSE(dv::ink::Input)
DV_FIELDS(dv::ink::PenBlocks, earlier, earlier_count, count, pad, blocks)
DV_DELIVERY(dv::ink::PenBlocks, ::dv::Delivery::OnRequest, earlier, blocks)
DV_SPARSE(dv::ink::PenBlocks)
