#include "davinci/lib/freehand.hpp"

#include "freehand_impl.hpp"

namespace dv::freehand {

namespace {

pf::Opts<double> opts(const Options& o) { return {o.size, o.thinning, o.smoothing, o.streamline, o.simulate_pressure, o.last}; }

const pf::Steps& steps() {
    static const pf::Steps s = pf::loopSteps();
    return s;
}

} // namespace

std::vector<Vec2> outline(std::span<const Vec3> points, const Options& o) {
    std::vector<double> xyz(points.size() * 3);
    for (size_t i = 0; i < points.size(); ++i) {
        xyz[3 * i] = points[i].x;
        xyz[3 * i + 1] = points[i].y;
        xyz[3 * i + 2] = points[i].z;
    }
    int n = int(points.size());
    std::vector<pf::SP<double>> sp(size_t(std::max(n, 5)) + 1);
    for (int cap = 16 * n + 128;; cap *= 2) {
        std::vector<pf::V2<double>> out(static_cast<size_t>(cap)), rt(static_cast<size_t>(cap));
        int ovf = 0;
        int m = pf::shape(xyz.data(), n, opts(o), steps(), sp.data(), out.data(), rt.data(), cap, ovf);
        if (ovf) continue;
        std::vector<Vec2> poly(static_cast<size_t>(m));
        for (int i = 0; i < m; ++i) poly[size_t(i)] = {float(out[size_t(i)].x), float(out[size_t(i)].y)};
        return poly;
    }
}

struct Live::State {
    Options o;
    pf::Live<double> lv{};
    std::vector<double> xyz;
    std::vector<pf::SP<double>> sp;
    std::vector<pf::V2<double>> left, right, tail;
    std::vector<Vec2> poly, settled_l, settled_r, live;
    size_t split = 0;
    int cap = 0;
};

Live::Live(const Options& o) : s_(std::make_unique<State>()) {
    s_->o = o;
    reset();
}

Live::~Live() = default;

void Live::restart() {
    pf::liveReset(s_->lv);
    s_->xyz.clear();
    s_->cap = 0;
}

void Live::reset() {
    restart();
    s_->settled_l.clear();
    s_->settled_r.clear();
    s_->live.clear();
    s_->split = 0;
}

std::span<const Vec2> Live::settled_left() const { return s_->settled_l; }
std::span<const Vec2> Live::settled_right() const { return s_->settled_r; }
std::span<const Vec2> Live::live() const { return s_->live; }
size_t Live::split() const { return s_->split; }

// Polygon = settled left ++ live[0, split) ++ reversed settled right ++ live[split, end).
const std::vector<Vec2>& Live::frame(std::span<const Vec3> points) {
    State& s = *s_;
    int n = int(points.size());
    s.poly.clear();
    if (!n) return s.poly;
    size_t had = s.xyz.size() / 3;
    if (size_t(n) < had) {
        reset();
        had = 0;
    }
    for (size_t i = had; i < size_t(n); ++i) {
        s.xyz.push_back(points[i].x);
        s.xyz.push_back(points[i].y);
        s.xyz.push_back(points[i].z);
    }
    if (s.sp.size() < size_t(n) + 6) s.sp.resize(size_t(n) * 2 + 16);
    if (s.cap < 16 * n + 128) {
        // Reshaping from the start after growing gives back the same settled points.
        s.cap = 32 * n + 256;
        s.left.assign(size_t(s.cap), {});
        s.right.assign(size_t(s.cap), {});
        pf::liveReset(s.lv);
    }
    s.tail.resize(512);
    int split = 0;
    pf::Opts<double> o = opts(s.o);
    int at = pf::liveFrame(s.lv, s.xyz.data(), n, o, steps(), s.sp.data(), s.left.data(), s.right.data(), s.cap, s.tail.data(), int(s.tail.size()), &split);
    if (s.lv.ovf) {
        restart();
        s.live.clear();
        s.split = 0;
        s.poly = outline(points, s.o);
        return s.poly;
    }
    auto f = [](const pf::V2<double>& v) { return Vec2{float(v.x), float(v.y)}; };
    s.live.clear();
    if (s.lv.append) {
        for (size_t i = s.settled_l.size(); i < size_t(s.lv.st.nl); ++i) s.settled_l.push_back(f(s.left[i]));
        for (size_t i = s.settled_r.size(); i < size_t(s.lv.st.nr); ++i) s.settled_r.push_back(f(s.right[i]));
        for (int i = 0; i < at; ++i) s.live.push_back(f(s.tail[size_t(i)]));
        s.split = size_t(split);
    } else {
        s.settled_l.clear();
        s.settled_r.clear();
        for (int i = 0; i < s.lv.st.nl; ++i) s.live.push_back(f(s.left[size_t(i)]));
        for (int i = 0; i < split; ++i) s.live.push_back(f(s.tail[size_t(i)]));
        for (int i = s.lv.st.nr - 1; i >= 0; --i) s.live.push_back(f(s.right[size_t(i)]));
        for (int i = split; i < at; ++i) s.live.push_back(f(s.tail[size_t(i)]));
        s.split = s.live.size();
    }
    s.poly.insert(s.poly.end(), s.settled_l.begin(), s.settled_l.end());
    s.poly.insert(s.poly.end(), s.live.begin(), s.live.begin() + long(s.split));
    s.poly.insert(s.poly.end(), s.settled_r.rbegin(), s.settled_r.rend());
    s.poly.insert(s.poly.end(), s.live.begin() + long(s.split), s.live.end());
    return s.poly;
}

} // namespace dv::freehand
