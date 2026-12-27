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

// Uniform grid over boxes for near pairs without testing all pairs; build()'s columns must outlive the pairs() calls.
class Grid {
public:
    template <class Most = NoLimits> void build(F32 minx, F32 miny, F32 maxx, F32 maxy, float cell, Most most = {});
    // Pairs (point i, box j) whose box, grown by radius r[i], contains the point. Returns how many were written.
    template <class Most = NoLimits> size_t pairs(F32 x, F32 y, F32 r, std::vector<int32_t>& point_out, std::vector<int32_t>& box_out, Most most = {}) const;

private:
    float cell_ = 1, x0_ = 0, y0_ = 0;
    int32_t nx_ = 0, ny_ = 0;
    std::vector<uint32_t> start_;
    std::vector<int32_t> items_;
    F32 minx_, miny_, maxx_, maxy_;
};

// Pairs (i, j), i < j, of points closer than r[i] + r[j].
template <class Most = NoLimits> size_t point_pairs(F32 x, F32 y, F32 r, float cell, std::vector<int32_t>& a_out, std::vector<int32_t>& b_out, Most most = {});

} // namespace dv::bulk
