#pragma once
#include <functional>
#include <string>
#include <vector>

#include "davinci/framework.hpp"
#include "davinci/lib/ink.hpp"

// The boards bench/big measures: a wide one of handwriting, one that also has text, images and agents' entities, and one of photos from a camera. A centred board is the mixed one with images only in the view at its middle, to tell what the others cost.
namespace big {

// An agent's entity: data its code works with, drawn by nothing.
struct AgentNote {
    double values[4] = {};
    uint32_t state = 0;
    uint32_t pad = 0;
};

// On one entity of the board: how often the main node said it is done with a change. On what an iPad makes as it joins: when it did, in microseconds of the clock both read.
struct Mark {
    uint64_t times = 0;
};

// The view an iPad of 13 inches has at its middle, one point a board unit.
constexpr dv::Vec2 kScreen{1376, 1032};
constexpr float kScreenScale = 2;

// What a bench must know of a board that it didn't make itself.
struct Plan {
    std::string kind;
    size_t things = 0;
    // How many entities stand under the iPad's board entity.
    size_t kids = 0;
    dv::Id mark;
    double side = 0;
    dv::Vec2d middle;
    // Those in the view at the middle, then others near it, nearest first.
    size_t in_view = 0;
    std::vector<dv::Id> near;

    void save(const std::string& dir) const;
    static Plan load(const std::string& dir);
};

// A pseudo-random stream, the same on every machine.
struct Random {
    uint64_t state = 1;
    uint64_t next();
    double unit() { return double(next() >> 11) / double(uint64_t(1) << 53); }
    double between(double low, double high) { return low + (high - low) * unit(); }
};

// Fills the board entity; `step` is called after every batch, so the world takes them in as it would while people work.
Plan fill(dv::World& w, dv::Id board, const std::string& kind, size_t things, const std::function<void()>& step);

// A few letters written with a Pencil at 240 samples a second.
std::vector<dv::ink::Sample> handwriting(Random& random);
dv::Id write_stroke(dv::World& w, dv::Id board, dv::Vec2d at, Random& random);

} // namespace big

DV_FIELDS(big::AgentNote, values, state, pad)
DV_FIELDS(big::Mark, times)
