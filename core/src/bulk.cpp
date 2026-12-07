#include "davinci/bulk.hpp"

#include <algorithm>
#include <cmath>

namespace dv::bulk {

namespace {

template <class F> void each2(F32 dst, F32 a, F&& f) {
    size_t n = std::min(dst.n, a.n);
    if (dst.stride == 1 && a.stride == 1) {
        float* __restrict d = dst.p;
        const float* __restrict s = a.p;
        for (size_t i = 0; i < n; ++i) d[i] = f(d[i], s[i]);
    } else {
        for (size_t i = 0; i < n; ++i) dst[i] = f(dst[i], a[i]);
    }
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

void Grid::build(F32 minx, F32 miny, F32 maxx, F32 maxy, float cell) {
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
    nx_ = std::max(1, int32_t((hx - lx) / cell_) + 1);
    ny_ = std::max(1, int32_t((hy - ly) / cell_) + 1);
    if (int64_t(nx_) * ny_ > int64_t(1) << 24) {
        float grow = std::sqrt(float(int64_t(nx_) * ny_) / float(1 << 24));
        cell_ *= grow;
        nx_ = std::max(1, int32_t((hx - lx) / cell_) + 1);
        ny_ = std::max(1, int32_t((hy - ly) / cell_) + 1);
    }
    start_.assign(size_t(nx_) * ny_ + 1, 0);
    auto range = [&](size_t i, int32_t& cx0, int32_t& cy0, int32_t& cx1, int32_t& cy1) {
        cx0 = std::clamp(int32_t((minx[i] - x0_) / cell_), 0, nx_ - 1);
        cy0 = std::clamp(int32_t((miny[i] - y0_) / cell_), 0, ny_ - 1);
        cx1 = std::clamp(int32_t((maxx[i] - x0_) / cell_), 0, nx_ - 1);
        cy1 = std::clamp(int32_t((maxy[i] - y0_) / cell_), 0, ny_ - 1);
    };
    for (size_t i = 0; i < n; ++i) {
        int32_t cx0, cy0, cx1, cy1;
        range(i, cx0, cy0, cx1, cy1);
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

size_t Grid::pairs(F32 x, F32 y, F32 r, std::vector<int32_t>& point_out, std::vector<int32_t>& box_out) const {
    size_t before = point_out.size();
    if (!nx_) return 0;
    for (size_t i = 0; i < x.n; ++i) {
        float px = x[i], py = y[i], rad = r.n ? r[i] : 0;
        int32_t cx0 = std::clamp(int32_t((px - rad - x0_) / cell_), 0, nx_ - 1);
        int32_t cx1 = std::clamp(int32_t((px + rad - x0_) / cell_), 0, nx_ - 1);
        int32_t cy0 = std::clamp(int32_t((py - rad - y0_) / cell_), 0, ny_ - 1);
        int32_t cy1 = std::clamp(int32_t((py + rad - y0_) / cell_), 0, ny_ - 1);
        size_t first = box_out.size();
        for (int32_t cy = cy0; cy <= cy1; ++cy)
            for (int32_t cx = cx0; cx <= cx1; ++cx) {
                size_t c = size_t(cy) * nx_ + cx;
                for (uint32_t k = start_[c]; k < start_[c + 1]; ++k) {
                    int32_t j = items_[k];
                    if (px + rad < minx_[size_t(j)] || px - rad > maxx_[size_t(j)] || py + rad < miny_[size_t(j)] || py - rad > maxy_[size_t(j)]) continue;
                    bool seen = false;
                    for (size_t q = first; q < box_out.size() && !seen; ++q) seen = box_out[q] == j;
                    if (seen) continue;
                    point_out.push_back(int32_t(i));
                    box_out.push_back(j);
                }
            }
    }
    return point_out.size() - before;
}

size_t point_pairs(F32 x, F32 y, F32 r, float cell, std::vector<int32_t>& a_out, std::vector<int32_t>& b_out) {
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
    int32_t nx = std::max(1, int32_t((hx - lx) / cell) + 1), ny = std::max(1, int32_t((hy - ly) / cell) + 1);
    if (int64_t(nx) * ny > int64_t(1) << 24) {
        cell *= std::sqrt(float(int64_t(nx) * ny) / float(1 << 24));
        nx = std::max(1, int32_t((hx - lx) / cell) + 1);
        ny = std::max(1, int32_t((hy - ly) / cell) + 1);
    }
    std::vector<uint32_t> start(size_t(nx) * ny + 1, 0);
    std::vector<int32_t> cell_of(n);
    for (size_t i = 0; i < n; ++i) {
        int32_t cx = std::clamp(int32_t((x[i] - lx) / cell), 0, nx - 1), cy = std::clamp(int32_t((y[i] - ly) / cell), 0, ny - 1);
        cell_of[i] = cy * nx + cx;
        ++start[size_t(cell_of[i]) + 1];
    }
    for (size_t c = 1; c < start.size(); ++c) start[c] += start[c - 1];
    std::vector<int32_t> items(n);
    std::vector<uint32_t> fill(start.begin(), start.end() - 1);
    for (size_t i = 0; i < n; ++i) items[fill[size_t(cell_of[i])]++] = int32_t(i);
    float rmax = 0;
    for (size_t i = 0; i < r.n; ++i) rmax = std::max(rmax, r[i]);
    int32_t reach = int32_t(std::ceil(2 * rmax / cell));
    for (size_t i = 0; i < n; ++i) {
        int32_t cx = cell_of[i] % nx, cy = cell_of[i] / nx;
        for (int32_t gy = std::max(0, cy - reach); gy <= std::min(ny - 1, cy + reach); ++gy)
            for (int32_t gx = std::max(0, cx - reach); gx <= std::min(nx - 1, cx + reach); ++gx) {
                size_t c = size_t(gy) * nx + gx;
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
    }
    return a_out.size() - before;
}

} // namespace dv::bulk
