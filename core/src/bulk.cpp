#include "davinci/bulk.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

namespace dv::bulk {

using detail::Cells;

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

// A box over more cells than this is tested with every point instead.
constexpr int64_t kMostCells = 4096;

[[noreturn]] void too_many(const char* search, size_t most, const char* what) { throw std::length_error(search + (" needs more than " + std::to_string(most)) + what); }

// What a search counts against its limits.
struct Counted {
    const char* search;
    Limits most;
    size_t cells = 0, tests = 0;
    void cover(size_t n) {
        if ((cells += n) > most.pairs) too_many(search, most.pairs, " cells: its boxes are too large for them");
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

constexpr Cells::Span kNone{Cells::kFar, Cells::kFar, -Cells::kFar, -Cells::kFar};

constexpr int64_t cells_in(const Cells::Span& s) { return int64_t(std::max(s.x1 - s.x0 + 1, 0)) * std::max(s.y1 - s.y0 + 1, 0); }

constexpr Cells::Span both(const Cells::Span& a, const Cells::Span& b) { return {std::min(a.x0, b.x0), std::min(a.y0, b.y0), std::max(a.x1, b.x1), std::max(a.y1, b.y1)}; }

// From how many slot s holds, in start[s + 2], to where its next one goes, in start[s + 1]: at the end that is where slot s + 1 starts.
void add_up(std::vector<uint32_t>& start) {
    uint32_t before = 0;
    for (uint32_t& s : start) s = before += s;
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

void detail::Cells::lay_out(const Span& all, size_t things) {
    const int64_t cells = cells_in(all);
    if (cells <= int64_t(8 * things)) {
        slots_ = size_t(cells);
        next_ = 1;
        row_ = uint32_t(all.x1 - all.x0 + 1);
        origin_ = uint32_t(all.x0) + uint32_t(all.y0) * row_;
        shift_ = 0;
        return;
    }
    slots_ = std::bit_ceil(std::max(2 * things, size_t(2)));
    shift_ = 32 - std::countr_zero(slots_);
    // A little over one slot, so that things which lie a round number of cells apart don't all share one.
    next_ = uint32_t(double(uint64_t(1) << shift_) * 1.03) | 1;
    // The golden section, which spreads any number of rows evenly.
    row_ = 0x9E3779B9;
    origin_ = 0;
}

template <class Most> void Grid::build(F32 minx, F32 miny, F32 maxx, F32 maxy, float cell, Most most) {
    [[maybe_unused]] auto count = count_for("Grid", most);
    minx_ = minx;
    miny_ = miny;
    maxx_ = maxx;
    maxy_ = maxy;
    cells_ = Cells(cell);
    spans_.resize(minx.n);
    wide_.clear();
    Cells::Span all = kNone;
    size_t things = 0;
    for (size_t i = 0; i < minx.n; ++i) {
        const Cells::Span span{cells_.along(minx[i]), cells_.along(miny[i]), cells_.along(maxx[i]), cells_.along(maxy[i])};
        const int64_t n = cells_in(span);
        if (n > kMostCells) {
            spans_[i] = kNone;
            wide_.push_back(int32_t(i));
            continue;
        }
        spans_[i] = span;
        if constexpr (kLimited<Most>) count.cover(size_t(n));
        if (n) all = both(all, span);
        things += size_t(n);
    }
    all_ = all;
    cells_.lay_out(all, things);
    start_.assign(cells_.slots() + 2, 0);
    items_.resize(things);
    const auto each_slot = [&](auto&& fn) {
        const Cells cells = cells_;
        for (size_t i = 0; i < spans_.size(); ++i) {
            const Cells::Span span = spans_[i];
            for (int32_t y = span.y0; y <= span.y1; ++y) {
                uint32_t at = cells.at(span.x0, y);
                for (int32_t x = span.x0; x <= span.x1; ++x, at += cells.next()) fn(cells.slot(at), int32_t(i));
            }
        }
    };
    each_slot([&](uint32_t s, int32_t) { ++start_[size_t(s) + 2]; });
    add_up(start_);
    each_slot([&](uint32_t s, int32_t i) { items_[start_[size_t(s) + 1]++] = i; });
}

template <class Most> size_t Grid::pairs(F32 x, F32 y, F32 r, std::vector<int32_t>& point_out, std::vector<int32_t>& box_out, Most most) const {
    [[maybe_unused]] auto count = count_for("Grid", most);
    const size_t before = point_out.size(), boxes = spans_.size();
    // Copies, which the compiler needn't read again after each pair that is written.
    const Cells cells = cells_;
    const Cells::Span all = all_;
    const F32 minx = minx_, miny = miny_, maxx = maxx_, maxy = maxy_;
    const uint32_t* const start = start_.data();
    const int32_t* const items = items_.data();
    for (size_t i = 0; i < x.n; ++i) {
        const float px = x[i], py = y[i], rad = r.n ? r[i] : 0;
        const auto inside = [&](int32_t j) { return !(px + rad < minx[size_t(j)] || px - rad > maxx[size_t(j)] || py + rad < miny[size_t(j)] || py - rad > maxy[size_t(j)]); };
        const auto found = [&](int32_t j) {
            point_out.push_back(int32_t(i));
            box_out.push_back(j);
        };
        const Cells::Span near{std::max(cells.along(px - rad), all.x0), std::max(cells.along(py - rad), all.y0), std::min(cells.along(px + rad), all.x1),
                               std::min(cells.along(py + rad), all.y1)};
        if (cells_in(near) > int64_t(boxes)) {
            if constexpr (kLimited<Most>) count.test(boxes);
            for (size_t j = 0; j < boxes; ++j)
                if (inside(int32_t(j))) found(int32_t(j));
        } else {
            for (int32_t cy = near.y0; cy <= near.y1; ++cy) {
                uint32_t at = cells.at(near.x0, cy);
                for (int32_t cx = near.x0; cx <= near.x1; ++cx, at += cells.next()) {
                    const uint32_t s = cells.slot(at), first = start[s], last = start[s + 1];
                    if constexpr (kLimited<Most>) count.test(1 + last - first);
                    for (uint32_t k = first; k < last; ++k) {
                        const int32_t j = items[k];
                        if (!inside(j)) continue;
                        // A box is found once: in the first cell that it shares with the point, and there the first time it stands in the slot.
                        const Cells::Span& box = spans_[size_t(j)];
                        if (cx == std::max(near.x0, box.x0) && cy == std::max(near.y0, box.y0) && (k == first || items[k - 1] != j)) found(j);
                    }
                }
            }
            if constexpr (kLimited<Most>) count.test(wide_.size());
            for (int32_t j : wide_)
                if (inside(j)) found(j);
        }
        if constexpr (kLimited<Most>) count.check(point_out.size() - before);
    }
    return point_out.size() - before;
}

template <class Most> size_t point_pairs(F32 x, F32 y, F32 r, float cell, std::vector<int32_t>& a_out, std::vector<int32_t>& b_out, Most most) {
    [[maybe_unused]] auto count = count_for("point_pairs", most);
    const size_t n = x.n, before = a_out.size();
    if (!(cell > 0)) cell = 1;
    float largest = 0;
    for (size_t i = 0; i < r.n; ++i) largest = std::max(largest, r[i]);
    double cells_near = std::ceil(2.0 * largest / cell);
    // Where a body has more cells near it than there are bodies, one cell holds them all.
    if (!((2 * cells_near + 1) * (cells_near + 1) <= double(n))) {
        cell = std::numeric_limits<float>::infinity();
        cells_near = 0;
    }
    const int32_t reach = int32_t(cells_near);
    Cells cells(cell);

    struct Place {
        int32_t x, y;
    };
    struct Body {
        float x, y, r;
        int32_t i;
        uint32_t at;
    };
    std::vector<Place> places(n);
    Cells::Span all = kNone;
    for (size_t i = 0; i < n; ++i) {
        places[i] = {cells.along(x[i]), cells.along(y[i])};
        all = both(all, {places[i].x, places[i].y, places[i].x, places[i].y});
    }
    // With room for the cells near the outermost bodies.
    cells.lay_out({all.x0 - reach, all.y0, all.x1 + reach, all.y1 + reach}, n);
    std::vector<uint32_t> start(cells.slots() + 2, 0);
    for (const Place& p : places) ++start[size_t(cells.slot(cells.at(p.x, p.y))) + 2];
    add_up(start);
    std::vector<Body> bodies(n);
    for (size_t i = 0; i < n; ++i) {
        const uint32_t at = cells.at(places[i].x, places[i].y);
        bodies[start[size_t(cells.slot(at)) + 1]++] = {x[i], y[i], r.n ? r[i] : 0, int32_t(i), at};
    }

    // Each body meets those after it in its own cell, those in the next cells of its row, and those in the rows after it.
    const uint32_t side = uint32_t(reach) * cells.next();
    for (uint32_t k = 0; k < n; ++k) {
        const Body body = bodies[k];
        for (int32_t row = 0; row <= reach; ++row) {
            const uint32_t at = body.at + uint32_t(row) * cells.row();
            const uint32_t first = cells.slot(row ? at - side : at), last = cells.slot(at + side), to = start[size_t(last) + 1];
            uint32_t q = row ? start[first] : k + 1;
            // Past the last slot comes the first.
            bool wraps = first > last;
            do {
                const uint32_t end = wraps ? uint32_t(n) : to;
                if constexpr (kLimited<Most>) count.test(1 + end - q);
                for (; q < end; ++q) {
                    const Body& other = bodies[q];
                    const float dx = body.x - other.x, dy = body.y - other.y, rr = body.r + other.r;
                    if (!(dx * dx + dy * dy < rr * rr)) continue;
                    // One from elsewhere that shares this slot is met where it is, or meets this body itself.
                    const Place &here = places[size_t(body.i)], &there = places[size_t(other.i)];
                    if (there.y != here.y + row || (!row && there.x < here.x)) continue;
                    a_out.push_back(std::min(body.i, other.i));
                    b_out.push_back(std::max(body.i, other.i));
                }
                q = 0;
            } while (std::exchange(wraps, false));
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
