#pragma once
// Stroke outline shaping: caps on, no taper, identity easing.

#include <cmath>
#include <cstdint>

#define HD inline

namespace dv::freehand::pf {

template <class T> struct V2 { T x, y; };

template <class T> HD T sqrtT(T v);
template <> HD double sqrtT<double>(double v) { return sqrt(v); }
template <> HD float sqrtT<float>(float v) { return sqrtf(v); }
template <class T> HD T hypT(T a, T b);
template <> HD double hypT<double>(double a, double b) { return hypot(a, b); }
template <> HD float hypT<float>(float a, float b) { return sqrtf(a * a + b * b); }
template <class T> HD T sinT(T v);
template <> HD double sinT<double>(double v) { return sin(v); }
template <> HD float sinT<float>(float v) { return sinf(v); }
template <class T> HD T cosT(T v);
template <> HD double cosT<double>(double v) { return cos(v); }
template <> HD float cosT<float>(float v) { return cosf(v); }

template <class T> HD T mn(T a, T b) { return a < b ? a : b; }
template <class T> HD T mx(T a, T b) { return a > b ? a : b; }
template <class T> HD V2<T> add(V2<T> a, V2<T> b) { return {a.x + b.x, a.y + b.y}; }
template <class T> HD V2<T> sub(V2<T> a, V2<T> b) { return {a.x - b.x, a.y - b.y}; }
template <class T> HD V2<T> mul(V2<T> a, T s) { return {a.x * s, a.y * s}; }
template <class T> HD V2<T> neg(V2<T> a) { return {-a.x, -a.y}; }
template <class T> HD V2<T> per(V2<T> a) { return {a.y, -a.x}; }
template <class T> HD T dpr(V2<T> a, V2<T> b) { return a.x * b.x + a.y * b.y; }
template <class T> HD T len(V2<T> a) { return hypT(a.x, a.y); }
template <class T> HD V2<T> uni(V2<T> a) { T l = len(a); return {a.x / l, a.y / l}; }
template <class T> HD T dist(V2<T> a, V2<T> b) { return hypT(a.y - b.y, a.x - b.x); }
template <class T> HD T dist2(V2<T> a, V2<T> b) { T dx = a.x - b.x, dy = a.y - b.y; return dx * dx + dy * dy; }
template <class T> HD V2<T> lrp(V2<T> a, V2<T> b, T t) { return add(a, mul(sub(b, a), t)); }
template <class T> HD V2<T> prj(V2<T> a, V2<T> b, T c) { return add(a, mul(b, c)); }
template <class T> HD V2<T> rot(V2<T> p, V2<T> c, T r) {
    T s = sinT(r), co = cosT(r), px = p.x - c.x, py = p.y - c.y;
    return {px * co - py * s + c.x, px * s + py * co + c.y};
}

template <class T> HD T fixedPi() { return T(3.14159265358979323846 + 1e-4); }

template <class T> struct Opts {
    T size, thinning, smoothing, streamline;
    bool simulatePressure, last;
};

// Trip counts of the cap and corner loops when stepped in doubles.
struct Steps { int corner, startCap, endCap, dot; };
inline int countLoop(double start, double step, bool inclusive) {
    int c = 0;
    for (double t = start; inclusive ? t <= 1 : t < 1; t += step) ++c;
    return c;
}
inline Steps loopSteps() {
    return {countLoop(0, 0.07692307692307693, true), countLoop(1.0 / 13, 1.0 / 13, true),
            countLoop(1.0 / 29, 1.0 / 29, false), countLoop(1.0 / 13, 1.0 / 13, true)};
}

template <class T> struct SP { V2<T> point; T pressure; V2<T> vector; T distance, rl; };

// Raw input: x, y, pressure triplets; pressure < 0 means missing.
template <class T>
HD int strokePoints(const T* xyz, int n, const Opts<T>& o, SP<T>* out, bool* reachedOut = nullptr) {
    if (n == 0) return 0;
    T s = T(0.15) + (T(1) - o.streamline) * T(0.85);
    T lx[5] = {}, ly[5] = {}, lp[5] = {};
    int m = n;
    const bool small = n <= 2;
    if (n == 2) {
        V2<T> a{xyz[0], xyz[1]}, b{xyz[3], xyz[4]};
        lx[0] = a.x; ly[0] = a.y; lp[0] = xyz[2];
        for (int t = 1; t < 5; ++t) {
            V2<T> q = lrp(a, b, T(t) / T(4));
            lx[t] = q.x; ly[t] = q.y; lp[t] = T(-1);
        }
        m = 5;
    } else if (n == 1) {
        lx[0] = xyz[0]; ly[0] = xyz[1]; lp[0] = xyz[2];
        lx[1] = xyz[0] + T(1); ly[1] = xyz[1] + T(1); lp[1] = xyz[2];
        m = 2;
    }
    auto RX = [&](int i) -> T { return small ? lx[i] : xyz[3 * i]; };
    auto RY = [&](int i) -> T { return small ? ly[i] : xyz[3 * i + 1]; };
    auto RP = [&](int i) -> T { return small ? lp[i] : xyz[3 * i + 2]; };

    SP<T> u0;
    u0.point = {RX(0), RY(0)};
    u0.pressure = RP(0) >= 0 ? RP(0) : T(0.25);
    u0.vector = {T(1), T(1)};
    u0.distance = 0;
    u0.rl = 0;
    out[0] = u0;
    int cnt = 1;
    bool reached = false;
    T p = 0;
    SP<T> prev = u0;
    int h = m - 1;
    for (int e = 1; e < m; ++e) {
        V2<T> le{RX(e), RY(e)};
        V2<T> t = (o.last && e == h) ? le : lrp(prev.point, le, s);
        if (t.x == prev.point.x && t.y == prev.point.y) continue;
        T r = dist(t, prev.point);
        p += r;
        if (e < h && !reached) {
            if (p < o.size) continue;
            reached = true;
        }
        V2<T> F = sub(prev.point, t);
        prev.point = t;
        prev.pressure = RP(e) >= 0 ? RP(e) : T(0.5);
        prev.vector = uni(F);
        prev.distance = r;
        prev.rl = p;
        out[cnt++] = prev;
    }
    out[0].vector = cnt > 1 ? out[1].vector : V2<T>{0, 0};
    if (reachedOut) *reachedOut = reached;
    return cnt;
}

template <class T> HD T simPressure(T prev, T distance, T size) {
    T rp = mn(T(1), distance / size);
    return mn(T(1), prev + (mn(T(1), T(1) - rp) - prev) * (rp * T(0.275)));
}
template <class T> HD T radius(T size, T thinning, T pressure) {
    return size * (T(0.5) - thinning * (T(0.5) - pressure));
}

template <class T> struct OState {
    T V, H, U;
    bool haveU, Y;
    V2<T> W, pl, pr;
    int nl, nr;
};

template <class T> HD OState<T> initState(const SP<T>* pts, int cnt, const Opts<T>& o) {
    OState<T> st;
    T acc = pts[0].pressure;
    int lim = cnt < 10 ? cnt : 10;
    for (int i = 0; i < lim; ++i) {
        T pr = pts[i].pressure;
        if (o.simulatePressure) pr = simPressure(acc, pts[i].distance, o.size);
        acc = (acc + pr) / T(2);
    }
    st.V = acc;
    st.H = radius(o.size, o.thinning, pts[cnt - 1].pressure);
    st.U = 0;
    st.haveU = false;
    st.Y = false;
    st.W = pts[0].vector;
    st.pl = pts[0].point;
    st.pr = pts[0].point;
    st.nl = st.nr = 0;
    return st;
}

template <class T> HD void push(V2<T>* buf, int& n, int cap, V2<T> v, int& ovf) {
    if (n < cap) buf[n] = v; else ovf = 1;
    ++n;
}

// One point's step of the outline loop.
template <class T>
HD void outlineStep(const SP<T>* pts, int cnt, int n, T F, T R2, const Opts<T>& o, const Steps& S,
                    OState<T>& st, V2<T>* L, V2<T>* Rt, int cap, int& ovf) {
    T a = pts[n].pressure;
    V2<T> s = pts[n].point, h = pts[n].vector;
    T v = pts[n].distance, b = pts[n].rl;
    bool x = n == cnt - 1;
    if (!x && F - b < T(3)) return;
    if (o.thinning != T(0)) {
        if (o.simulatePressure) a = simPressure(st.V, v, o.size);
        st.H = radius(o.size, o.thinning, a);
    } else {
        st.H = o.size / T(2);
    }
    if (!st.haveU) { st.U = st.H; st.haveU = true; }
    st.H = mx(T(0.01), st.H * T(1));
    V2<T> k = (x ? pts[n] : pts[n + 1]).vector;
    T A = x ? T(1) : dpr(h, k);
    bool j = dpr(h, st.W) < T(0) && !st.Y;
    bool M = A < T(0);
    if (j || M) {
        V2<T> E = mul(per(st.W), st.H);
        V2<T> tl{0, 0}, tr{0, 0};
        T t = 0;
        const T stp = T(0.07692307692307693);
        for (int i = 0; i < S.corner; ++i) {
            tl = rot(sub(s, E), s, fixedPi<T>() * t);
            push(L, st.nl, cap, tl, ovf);
            tr = rot(add(s, E), s, fixedPi<T>() * -t);
            push(Rt, st.nr, cap, tr, ovf);
            t += stp;
        }
        st.pl = tl;
        st.pr = tr;
        if (M) st.Y = true;
        return;
    }
    st.Y = false;
    if (x) {
        V2<T> E = mul(per(h), st.H);
        push(L, st.nl, cap, sub(s, E), ovf);
        push(Rt, st.nr, cap, add(s, E), ovf);
        return;
    }
    V2<T> E = mul(per(lrp(k, h, A)), st.H);
    V2<T> tl = sub(s, E);
    if (n <= 1 || dist2(st.pl, tl) > R2) { push(L, st.nl, cap, tl, ovf); st.pl = tl; }
    V2<T> tr = add(s, E);
    if (n <= 1 || dist2(st.pr, tr) > R2) { push(Rt, st.nr, cap, tr, ovf); st.pr = tr; }
    st.V = a;
    st.W = h;
}

template <class T> HD int startCap(V2<T> center, V2<T> rightPoint, const Steps& S, V2<T>* out, int at, int cap, int& ovf) {
    T step = T(1) / T(13), t = step;
    for (int i = 0; i < S.startCap; ++i) { push(out, at, cap, rot(rightPoint, center, fixedPi<T>() * t), ovf); t += step; }
    return at;
}
template <class T> HD int endCap(V2<T> center, V2<T> dir, T r, const Steps& S, V2<T>* out, int at, int cap, int& ovf) {
    V2<T> start = prj(center, dir, r);
    T step = T(1) / T(29), t = step;
    for (int i = 0; i < S.endCap; ++i) { push(out, at, cap, rot(start, center, fixedPi<T>() * T(3) * t), ovf); t += step; }
    return at;
}
template <class T> HD int dotShape(V2<T> center, T r, const Steps& S, V2<T>* out, int cap, int& ovf) {
    V2<T> d = sub(center, add(center, V2<T>{T(1), T(1)}));
    V2<T> start = prj(center, uni(per(d)), -r);
    T step = T(1) / T(13), t = step;
    int at = 0;
    for (int i = 0; i < S.dot; ++i) { push(out, at, cap, rot(start, center, fixedPi<T>() * T(2) * t), ovf); t += step; }
    return at;
}

// Caps and final assembly: out = L ++ endCap ++ reverse(R) ++ startCap. L is already out[0..nl).
template <class T>
HD int finish(const SP<T>* pts, int cnt, const OState<T>& st, const Steps& S, V2<T>* out, const V2<T>* Rt, int cap, int& ovf) {
    V2<T> X = pts[0].point;
    V2<T> Z = pts[cnt - 1].point;
    int at = st.nl;
    at = endCap(Z, per(neg(pts[cnt - 1].vector)), st.H, S, out, at, cap, ovf);
    for (int i = st.nr - 1; i >= 0; --i) push(out, at, cap, Rt[i], ovf);
    at = startCap(X, Rt[0], S, out, at, cap, ovf);
    return at;
}

// Whole-stroke shaping. Returns the outline point count.
template <class T>
HD int shape(const T* xyz, int n, const Opts<T>& o, const Steps& S, SP<T>* sp, V2<T>* out, V2<T>* Rt, int cap, int& ovf) {
    if (n == 0 || o.size <= 0) return 0;
    int cnt = strokePoints(xyz, n, o, sp);
    if (cnt == 0) return 0;
    OState<T> st = initState(sp, cnt, o);
    T F = sp[cnt - 1].rl;
    T R2 = (o.size * o.smoothing) * (o.size * o.smoothing);
    for (int i = 0; i < cnt; ++i) outlineStep(sp, cnt, i, F, R2, o, S, st, out, Rt, cap, ovf);
    if (cnt == 1) return dotShape(sp[0].point, st.U != T(0) ? st.U : st.H, S, out, cap, ovf);
    return finish(sp, cnt, st, S, out, Rt, cap, ovf);
}

// Tail-only reshaping: committed points stay in L/Rt; each frame writes [tailL, endCap, tailR reversed, startCap].
template <class T> struct Live {
    int nraw, cnt, c, ovf;
    bool append;
    T p;
    SP<T> prev;
    OState<T> st;
};

template <class T> HD void liveReset(Live<T>& lv) { lv.nraw = 0; lv.cnt = 0; lv.c = 0; lv.ovf = 0; lv.append = false; lv.p = 0; }

template <class T>
HD int liveFrame(Live<T>& lv, const T* xyz, int nraw, const Opts<T>& o, const Steps& S, SP<T>* sp,
                 V2<T>* L, V2<T>* Rt, int cap, V2<T>* tail, int tailCap, int* tailSplit) {
    T s = T(0.15) + (T(1) - o.streamline) * T(0.85);
    if (!lv.append) {
        bool reached = false;
        lv.cnt = strokePoints(xyz, nraw, o, sp, &reached);
        lv.c = 0;
        lv.st = initState(sp, lv.cnt, o);
        if (reached && nraw >= 3 && lv.cnt >= 10) {
            lv.append = true;
            lv.prev = sp[lv.cnt - 1];
            lv.p = sp[lv.cnt - 1].rl;
        }
    } else {
        for (int e = lv.nraw; e < nraw; ++e) {
            V2<T> le{xyz[3 * e], xyz[3 * e + 1]};
            V2<T> t = lrp(lv.prev.point, le, s);
            if (t.x == lv.prev.point.x && t.y == lv.prev.point.y) continue;
            T r = dist(t, lv.prev.point);
            lv.p += r;
            V2<T> F = sub(lv.prev.point, t);
            lv.prev.point = t;
            lv.prev.pressure = xyz[3 * e + 2] >= 0 ? xyz[3 * e + 2] : T(0.5);
            lv.prev.vector = uni(F);
            lv.prev.distance = r;
            lv.prev.rl = lv.p;
            sp[lv.cnt++] = lv.prev;
        }
    }
    lv.nraw = nraw;
    int cnt = lv.cnt;
    T F = sp[cnt - 1].rl;
    T R2 = (o.size * o.smoothing) * (o.size * o.smoothing);
    if (lv.append) {
        while (lv.c < cnt - 1 && F - sp[lv.c].rl >= T(3)) {
            outlineStep(sp, cnt, lv.c, F, R2, o, S, lv.st, L, Rt, cap, lv.ovf);
            ++lv.c;
        }
    } else {
        lv.st.nl = lv.st.nr = 0;
    }
    // Per-frame part: everything after the committed prefix, then the caps.
    OState<T> t = lv.st;
    int baseL = t.nl, baseR = t.nr;
    V2<T> tl[64], tr[64];
    int ovf = 0;
    t.nl = 0; t.nr = 0;
    int from = lv.append ? lv.c : 0;
    if (!lv.append) { t = initState(sp, cnt, o); }
    for (int i = from; i < cnt; ++i) {
        if (lv.append) outlineStep(sp, cnt, i, F, R2, o, S, t, tl, tr, 64, ovf);
        else outlineStep(sp, cnt, i, F, R2, o, S, t, L, Rt, cap, lv.ovf);
    }
    int at = 0;
    if (lv.append) {
        for (int i = 0; i < t.nl; ++i) push(tail, at, tailCap, tl[i], ovf);
        at = endCap(sp[cnt - 1].point, per(neg(sp[cnt - 1].vector)), t.H, S, tail, at, tailCap, ovf);
        for (int i = t.nr - 1; i >= 0; --i) push(tail, at, tailCap, tr[i], ovf);
        *tailSplit = at;
        V2<T> r0 = baseR > 0 ? Rt[0] : tr[0];
        at = startCap(sp[0].point, r0, S, tail, at, tailCap, ovf);
    } else {
        // Not yet stable: a full outline into L, tail holds caps only.
        lv.st = t;
        at = endCap(sp[cnt - 1].point, per(neg(sp[cnt - 1].vector)), t.H, S, tail, at, tailCap, ovf);
        *tailSplit = at;
        at = startCap(sp[0].point, Rt[0], S, tail, at, tailCap, ovf);
        (void)baseL;
    }
    if (ovf) lv.ovf = 1;
    return at;
}

} // namespace dv::freehand::pf

#undef HD
