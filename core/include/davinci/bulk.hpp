#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// Operations over whole component columns, native on both devices; on the iPad the interpreter only directs them.
namespace dv::bulk {

// A float column, possibly strided (a field inside an array of component structs).
struct F32 {
    float* p = nullptr;
    size_t n = 0;
    size_t stride = 1;
    float& operator[](size_t i) const { return p[i * stride]; }
};

struct I32 {
    int32_t* p = nullptr;
    size_t n = 0;
    int32_t& operator[](size_t i) const { return p[i]; }
};

// Field `member` of every row of a component array, as a strided float column.
template <class C> F32 field(C* rows, size_t n, float C::*member) {
    static_assert(sizeof(C) % sizeof(float) == 0, "component size must be a multiple of 4 bytes");
    return {&(rows->*member), n, sizeof(C) / sizeof(float)};
}

void add(F32 dst, F32 a, F32 b);
void sub(F32 dst, F32 a, F32 b);
void mul(F32 dst, F32 a, F32 b);
void div(F32 dst, F32 a, F32 b);
void add_s(F32 dst, float s);
void scale(F32 dst, F32 a, float s);
void axpy(F32 dst, float a, F32 x);
void clamp(F32 dst, float lo, float hi);
void sqrt(F32 dst, F32 a);
void copy(F32 dst, F32 a);
void fill(F32 dst, float v);
float sum(F32 a);
void gather(F32 dst, F32 src, I32 idx);
void scatter_add(F32 dst, I32 idx, F32 src);
// dst[i] = a[i] where cond[i] < 0, unchanged elsewhere.
void select_lt0(F32 dst, F32 cond, F32 a);
// Writes the indices i with a[i] < lo into out; returns how many.
size_t select_idx(I32 out, F32 a, float lo);

// How much a search for near pairs may do; one that needs more ends in a std::length_error.
struct Limits {
    size_t pairs, tests;
};
// As on the main node: a search with these runs to its end, and is compiled without the counting.
struct NoLimits {};

namespace detail {

// Square cells without an end, in a table of slots whose size follows what lies in them: where that is far apart, cells share slots.
class Cells {
public:
    // The cells from one to another, both counted.
    struct Span {
        int32_t x0, y0, x1, y1;
    };
    explicit Cells(float size = 1) : per_unit_(1 / double(size > 0 ? size : 1)) {}
    // Makes the table for this many things, which all lie in `all`.
    void lay_out(const Span& all, size_t things);
    size_t slots() const { return slots_; }
    // Cells are counted this far each way; beyond it a float is coarser than any cell.
    static constexpr int32_t kFar = 1 << 29;
    // Which cell v lies in, along x or y; the one around zero is twice as wide.
    int32_t along(float v) const {
        const double c = v * per_unit_;
        if (!(c > -kFar)) return -kFar;
        return c < kFar ? int32_t(c) : kFar;
    }
    // Where a cell is in the table, finer than its slot; the next one along x is next() further, and the next row row().
    uint32_t at(int32_t x, int32_t y) const { return uint32_t(x) * next_ + uint32_t(y) * row_ - origin_; }
    uint32_t next() const { return next_; }
    uint32_t row() const { return row_; }
    uint32_t slot(uint32_t at) const { return at >> shift_; }

private:
    double per_unit_;
    size_t slots_ = 0;
    uint32_t next_ = 1, row_ = 0, origin_ = 0;
    int shift_ = 0;
};

} // namespace detail

// Uniform grid over boxes for near pairs without testing all pairs; build()'s columns must outlive the pairs() calls.
class Grid {
public:
    template <class Most = NoLimits> void build(F32 minx, F32 miny, F32 maxx, F32 maxy, float cell, Most most = {});
    // Pairs (point i, box j) whose box, grown by radius r[i], contains the point. Returns how many were written.
    template <class Most = NoLimits> size_t pairs(F32 x, F32 y, F32 r, std::vector<int32_t>& point_out, std::vector<int32_t>& box_out, Most most = {}) const;

private:
#ifdef __wasm__
    // In agents' code on an iPad: which of the iPad's grids this is.
    int32_t number_ = 0;
#endif
    detail::Cells cells_;
    // All cells that boxes lie in, but for those over too many.
    detail::Cells::Span all_{0, 0, -1, -1};
    F32 minx_, miny_, maxx_, maxy_;
    std::vector<uint32_t> start_;
    std::vector<detail::Cells::Span> spans_;
    // The boxes in each slot, and those over too many cells to be there.
    std::vector<int32_t> items_, wide_;
};

// Pairs (i, j), i < j, of points closer than r[i] + r[j], in an order that is the same on every machine.
template <class Most = NoLimits> size_t point_pairs(F32 x, F32 y, F32 r, float cell, std::vector<int32_t>& a_out, std::vector<int32_t>& b_out, Most most = {});

} // namespace dv::bulk
