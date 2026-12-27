#include "davinci/bulk.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>
#include <type_traits>

namespace dv::bulk {

namespace {

template <class F> void each2(F32 dst, F32 a, F&& f) {
    size_t n = std::min(dst.n, a.n);
    if (dst.stride == 1 && a.stride == 1) {
        float* d = dst.p;
        const float* s = a.p;
        for (size_t i = 0; i < n; ++i) d[i] = f(d[i], s[i]);
    } else {
        for (size_t i = 0; i < n; ++i) dst[i] = f(dst[i], a[i]);
    }
}

constexpr int32_t kMaxCellsPerAxis = 4096;

[[noreturn]] void too_many(const char* search, size_t most, const char* what) { throw std::length_error(search + (" needs more than " + std::to_string(most)) + what); }

// What a search counts against its limits.
struct Counted {
    const char* search;
    Limits most;
    size_t cells = 0, tests = 0;
    void cover(int32_t wide, int32_t high) {
        if ((cells += size_t(std::max(wide, 0)) * size_t(std::max(high, 0))) > most.pairs) too_many(search, most.pairs, " cells: its boxes are too large for them");
    }
    void test(size_t n) { tests += n; }
    void check() const {
        if (tests > most.tests) too_many(search, most.tests, " tests: too many lie in one place");
    }
    void check(size_t pairs) const {
        check();
        if (pairs > most.pairs) too_many(search, most.pairs, " pairs: too many lie in one place");
    }
};

Counted count_for(const char* search, Limits most) { return {search, most}; }
NoLimits count_for(const char*, NoLimits most) { return most; }
template <class Most> constexpr bool kLimited = std::is_same_v<Most, Limits>;

// Cell index of v, clamped to [0, n) before converting, so huge or non-finite coordinates stay defined.
int32_t cell_of(float v, float origin, float cell, int32_t n) {
    float c = (v - origin) / cell;
    if (!(c > 0)) return 0;
    if (c >= float(n - 1)) return n - 1;
    return int32_t(c);
}

// Cells along an extent, at most kMaxCellsPerAxis; grows the cell size when the extent would need more.
int32_t axis_cells(float extent, float& cell) {
    if (!(extent > 0)) return 1;
    if (extent / cell >= float(kMaxCellsPerAxis)) cell = extent / float(kMaxCellsPerAxis - 1);
    return std::max(1, int32_t(extent / cell) + 1);
}

template <class F> void each3(F32 dst, F32 a, F32 b, F&& f) {
    size_t n = std::min({dst.n, a.n, b.n});
    if (dst.stride == 1 && a.stride == 1 && b.stride == 1) {
        float* d = dst.p;
        const float* x = a.p;
        const float* y = b.p;
        for (size_t i = 0; i < n; ++i) d[i] = f(x[i], y[i]);
    } else {
        for (size_t i = 0; i < n; ++i) dst[i] = f(a[i], b[i]);
    }
}

} // namespace

void add(F32 dst, F32 a, F32 b) { each3(dst, a, b, [](float x, float y) { return x + y; }); }
void sub(F32 dst, F32 a, F32 b) { each3(dst, a, b, [](float x, float y) { return x - y; }); }
void mul(F32 dst, F32 a, F32 b) { each3(dst, a, b, [](float x, float y) { return x * y; }); }
void div(F32 dst, F32 a, F32 b) { each3(dst, a, b, [](float x, float y) { return x / y; }); }
void add_s(F32 dst, float s) { each2(dst, dst, [s](float d, float) { return d + s; }); }
void scale(F32 dst, F32 a, float s) { each2(dst, a, [s](float, float x) { return x * s; }); }
void axpy(F32 dst, float a, F32 x) { each2(dst, x, [a](float d, float v) { return d + a * v; }); }
void clamp(F32 dst, float lo, float hi) { each2(dst, dst, [lo, hi](float d, float) { return d < lo ? lo : (d > hi ? hi : d); }); }
void sqrt(F32 dst, F32 a) { each2(dst, a, [](float, float x) { return std::sqrt(x); }); }
void copy(F32 dst, F32 a) { each2(dst, a, [](float, float x) { return x; }); }
void fill(F32 dst, float v) { each2(dst, dst, [v](float, float) { return v; }); }

float sum(F32 a) {
    double s = 0;
    for (size_t i = 0; i < a.n; ++i) s += a[i];
    return float(s);
}

void gather(F32 dst, F32 src, I32 idx) {
    size_t n = std::min(dst.n, idx.n);
    for (size_t i = 0; i < n; ++i) dst[i] = src[size_t(idx[i])];
}

void scatter_add(F32 dst, I32 idx, F32 src) {
    size_t n = std::min(src.n, idx.n);
    for (size_t i = 0; i < n; ++i) dst[size_t(idx[i])] += src[i];
}

void select_lt0(F32 dst, F32 cond, F32 a) {
    size_t n = std::min({dst.n, cond.n, a.n});
    for (size_t i = 0; i < n; ++i)
        if (cond[i] < 0) dst[i] = a[i];
}

size_t select_idx(I32 out, F32 a, float lo) {
    size_t k = 0;
    for (size_t i = 0; i < a.n && k < out.n; ++i)
        if (a[i] < lo) out[k++] = int32_t(i);
    return k;
}

template <class Most> void Grid::build(F32 minx, F32 miny, F32 maxx, F32 maxy, float cell, Most most) {
    [[maybe_unused]] auto count = count_for("Grid", most);
    minx_ = minx;
    miny_ = miny;
    maxx_ = maxx;
    maxy_ = maxy;
    cell_ = cell > 0 ? cell : 1;
    size_t n = minx.n;
    if (!n) {
        nx_ = ny_ = 0;
        start_.assign(1, 0);
        items_.clear();
        return;
    }
    float lx = minx[0], ly = miny[0], hx = maxx[0], hy = maxy[0];
    for (size_t i = 1; i < n; ++i) {
        lx = std::min(lx, minx[i]);
        ly = std::min(ly, miny[i]);
        hx = std::max(hx, maxx[i]);
        hy = std::max(hy, maxy[i]);
    }
    x0_ = lx;
    y0_ = ly;
    float extent = std::max(hx - lx, hy - ly);
    axis_cells(extent, cell_);
    nx_ = axis_cells(hx - lx, cell_);
    ny_ = axis_cells(hy - ly, cell_);
    start_.assign(size_t(nx_) * ny_ + 1, 0);
    auto range = [&](size_t i, int32_t& cx0, int32_t& cy0, int32_t& cx1, int32_t& cy1) {
        cx0 = cell_of(minx[i], x0_, cell_, nx_);
        cy0 = cell_of(miny[i], y0_, cell_, ny_);
        cx1 = cell_of(maxx[i], x0_, cell_, nx_);
        cy1 = cell_of(maxy[i], y0_, cell_, ny_);
    };
    for (size_t i = 0; i < n; ++i) {
        int32_t cx0, cy0, cx1, cy1;
        range(i, cx0, cy0, cx1, cy1);
        if constexpr (kLimited<Most>) count.cover(cx1 - cx0 + 1, cy1 - cy0 + 1);
        for (int32_t cy = cy0; cy <= cy1; ++cy)
            for (int32_t cx = cx0; cx <= cx1; ++cx) ++start_[size_t(cy) * nx_ + cx + 1];
    }
    for (size_t c = 1; c < start_.size(); ++c) start_[c] += start_[c - 1];
    items_.resize(start_.back());
    std::vector<uint32_t> fill(start_.begin(), start_.end() - 1);
    for (size_t i = 0; i < n; ++i) {
        int32_t cx0, cy0, cx1, cy1;
        range(i, cx0, cy0, cx1, cy1);
        for (int32_t cy = cy0; cy <= cy1; ++cy)
            for (int32_t cx = cx0; cx <= cx1; ++cx) items_[fill[size_t(cy) * nx_ + cx]++] = int32_t(i);
    }
}

template <class Most> size_t Grid::pairs(F32 x, F32 y, F32 r, std::vector<int32_t>& point_out, std::vector<int32_t>& box_out, Most most) const {
    [[maybe_unused]] auto count = count_for("Grid", most);
    size_t before = point_out.size();
    if (!nx_) return 0;
    for (size_t i = 0; i < x.n; ++i) {
        float px = x[i], py = y[i], rad = r.n ? r[i] : 0;
        int32_t cx0 = cell_of(px - rad, x0_, cell_, nx_), cx1 = cell_of(px + rad, x0_, cell_, nx_);
        int32_t cy0 = cell_of(py - rad, y0_, cell_, ny_), cy1 = cell_of(py + rad, y0_, cell_, ny_);
        size_t first = box_out.size();
        for (int32_t cy = cy0; cy <= cy1; ++cy)
            for (int32_t cx = cx0; cx <= cx1; ++cx) {
                size_t c = size_t(cy) * nx_ + cx;
                if constexpr (kLimited<Most>) count.test(1 + start_[c + 1] - start_[c]);
                for (uint32_t k = start_[c]; k < start_[c + 1]; ++k) {
                    int32_t j = items_[k];
                    if (px + rad < minx_[size_t(j)] || px - rad > maxx_[size_t(j)] || py + rad < miny_[size_t(j)] || py - rad > maxy_[size_t(j)]) continue;
                    if constexpr (kLimited<Most>) {
                        count.test(box_out.size() - first);
                        count.check();
                    }
                    bool seen = false;
                    for (size_t q = first; q < box_out.size() && !seen; ++q) seen = box_out[q] == j;
                    if (seen) continue;
                    point_out.push_back(int32_t(i));
                    box_out.push_back(j);
                }
            }
        if constexpr (kLimited<Most>) count.check(point_out.size() - before);
    }
    return point_out.size() - before;
}

template <class Most> size_t point_pairs(F32 x, F32 y, F32 r, float cell, std::vector<int32_t>& a_out, std::vector<int32_t>& b_out, Most most) {
    [[maybe_unused]] auto count = count_for("point_pairs", most);
    size_t n = x.n, before = a_out.size();
    if (!n) return 0;
    float lx = x[0], ly = y[0], hx = x[0], hy = y[0];
    for (size_t i = 1; i < n; ++i) {
        lx = std::min(lx, x[i]);
        ly = std::min(ly, y[i]);
        hx = std::max(hx, x[i]);
        hy = std::max(hy, y[i]);
    }
    cell = cell > 0 ? cell : 1;
    axis_cells(std::max(hx - lx, hy - ly), cell);
    int32_t nx = axis_cells(hx - lx, cell), ny = axis_cells(hy - ly, cell);
    std::vector<uint32_t> start(size_t(nx) * ny + 1, 0);
    std::vector<int32_t> home(n);
    for (size_t i = 0; i < n; ++i) {
        home[i] = cell_of(y[i], ly, cell, ny) * nx + cell_of(x[i], lx, cell, nx);
        ++start[size_t(home[i]) + 1];
    }
    for (size_t c = 1; c < start.size(); ++c) start[c] += start[c - 1];
    std::vector<int32_t> items(n);
    std::vector<uint32_t> fill(start.begin(), start.end() - 1);
    for (size_t i = 0; i < n; ++i) items[fill[size_t(home[i])]++] = int32_t(i);
    float rmax = 0;
    for (size_t i = 0; i < r.n; ++i) rmax = std::max(rmax, r[i]);
    float reach_f = std::ceil(2 * rmax / cell);
    int32_t reach = reach_f >= float(std::max(nx, ny)) || !(reach_f >= 0) ? std::max(nx, ny) : int32_t(reach_f);
    for (size_t i = 0; i < n; ++i) {
        int32_t cx = home[i] % nx, cy = home[i] / nx;
        for (int32_t gy = std::max(0, cy - reach); gy <= std::min(ny - 1, cy + reach); ++gy)
            for (int32_t gx = std::max(0, cx - reach); gx <= std::min(nx - 1, cx + reach); ++gx) {
                size_t c = size_t(gy) * nx + gx;
                if constexpr (kLimited<Most>) count.test(1 + start[c + 1] - start[c]);
                for (uint32_t k = start[c]; k < start[c + 1]; ++k) {
                    size_t j = size_t(items[k]);
                    if (j <= i) continue;
                    float dx = x[i] - x[j], dy = y[i] - y[j], rr = (r.n ? r[i] + r[j] : 0);
                    if (dx * dx + dy * dy < rr * rr) {
                        a_out.push_back(int32_t(i));
                        b_out.push_back(int32_t(j));
                    }
                }
            }
        if constexpr (kLimited<Most>) count.check(a_out.size() - before);
    }
    return a_out.size() - before;
}

template void Grid::build(F32, F32, F32, F32, float, NoLimits);
template void Grid::build(F32, F32, F32, F32, float, Limits);
template size_t Grid::pairs(F32, F32, F32, std::vector<int32_t>&, std::vector<int32_t>&, NoLimits) const;
template size_t Grid::pairs(F32, F32, F32, std::vector<int32_t>&, std::vector<int32_t>&, Limits) const;
template size_t point_pairs(F32, F32, F32, float, std::vector<int32_t>&, std::vector<int32_t>&, NoLimits);
template size_t point_pairs(F32, F32, F32, float, std::vector<int32_t>&, std::vector<int32_t>&, Limits);

} // namespace dv::bulk
