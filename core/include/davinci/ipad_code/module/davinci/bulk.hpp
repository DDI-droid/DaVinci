#pragma once
#include_next "davinci/bulk.hpp"

#include "davinci/calls.hpp"

// The same operations over whole columns: the iPad runs them itself, on this module's memory.
namespace dv::bulk {

DV_CALL(bulk_add) void add(F32 dst, F32 a, F32 b);
DV_CALL(bulk_sub) void sub(F32 dst, F32 a, F32 b);
DV_CALL(bulk_mul) void mul(F32 dst, F32 a, F32 b);
DV_CALL(bulk_div) void div(F32 dst, F32 a, F32 b);
DV_CALL(bulk_add_s) void add_s(F32 dst, float s);
DV_CALL(bulk_scale) void scale(F32 dst, F32 a, float s);
DV_CALL(bulk_axpy) void axpy(F32 dst, float a, F32 x);
DV_CALL(bulk_clamp) void clamp(F32 dst, float lo, float hi);
DV_CALL(bulk_sqrt) void sqrt(F32 dst, F32 a);
DV_CALL(bulk_copy) void copy(F32 dst, F32 a);
DV_CALL(bulk_fill) void fill(F32 dst, float v);
DV_CALL(bulk_sum) float sum(F32 a);
DV_CALL(bulk_gather) void gather(F32 dst, F32 src, I32 idx);
DV_CALL(bulk_scatter_add) void scatter_add(F32 dst, I32 idx, F32 src);
DV_CALL(bulk_select_lt0) void select_lt0(F32 dst, F32 cond, F32 a);
DV_CALL(bulk_select_idx) size_t select_idx(I32 out, F32 a, float lo);

namespace calls {
// Each finds pairs and says how many; take_pairs then writes them here.
DV_CALL(point_pairs) uint32_t point_pairs(F32 x, F32 y, F32 r, float cell);
DV_CALL(grid_pairs) uint32_t grid_pairs(int32_t grid, F32 x, F32 y, F32 r);
DV_CALL(take_pairs) void take_pairs(int32_t* a, size_t na, int32_t* b, size_t nb);
// Gives the grid's number, good until the turn ends.
DV_CALL(grid) int32_t grid(F32 minx, F32 miny, F32 maxx, F32 maxy, float cell);
} // namespace calls

inline size_t take_pairs(size_t n, std::vector<int32_t>& a, std::vector<int32_t>& b) {
    a.resize(a.size() + n);
    b.resize(b.size() + n);
    calls::take_pairs(a.data() + a.size() - n, n, b.data() + b.size() - n, n);
    return n;
}
template <> inline size_t point_pairs(F32 x, F32 y, F32 r, float cell, std::vector<int32_t>& a_out, std::vector<int32_t>& b_out, NoLimits) {
    return take_pairs(calls::point_pairs(x, y, r, cell), a_out, b_out);
}
// The grid itself is on the iPad; here nx_ is its number.
template <> inline void Grid::build(F32 minx, F32 miny, F32 maxx, F32 maxy, float cell, NoLimits) { nx_ = calls::grid(minx, miny, maxx, maxy, cell); }
template <> inline size_t Grid::pairs(F32 x, F32 y, F32 r, std::vector<int32_t>& point_out, std::vector<int32_t>& box_out, NoLimits) const {
    return nx_ ? take_pairs(calls::grid_pairs(nx_, x, y, r), point_out, box_out) : 0;
}

} // namespace dv::bulk
