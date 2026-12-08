#include "davinci/lib/ink.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <memory>
#include <unordered_map>
#include <unordered_set>

#include "davinci/bytes.hpp"
#include "davinci/lib/freehand.hpp"
#include "davinci/payloads.hpp"

namespace dv::ink {

namespace pack {

namespace {

constexpr float Sample::* kMember[kFields] = {&Sample::x, &Sample::y, &Sample::pressure, &Sample::t, &Sample::altitude, &Sample::azimuth, &Sample::roll};
constexpr double kLimit = double(int64_t(1) << 40);
// Records one stream may decode to, so bytes from a peer cannot ask for unbounded memory.
constexpr size_t kMaxRecords = size_t(1) << 22;
constexpr uint32_t kMaxWidth = 56;

uint64_t zig(int64_t v) { return (uint64_t(v) << 1) ^ uint64_t(v >> 63); }
int64_t unzig(uint64_t v) { return int64_t(v >> 1) ^ -int64_t(v & 1); }
int64_t plus(int64_t a, int64_t b) { return int64_t(uint64_t(a) + uint64_t(b)); }

int64_t quantize(float v, float step) {
    double q = std::round(double(v) / double(step));
    return std::isfinite(q) ? int64_t(std::clamp(q, -kLimit, kLimit)) : 0;
}

float value(int64_t q, float step) { return float(double(q) * double(step)); }

bool has(const State& s, uint32_t f) { return s.fields & (1u << f); }

void put(std::vector<std::byte>& out, uint8_t b) { out.push_back(std::byte(b)); }

void put_var(std::vector<std::byte>& out, uint64_t v) {
    for (; v >= 0x80; v >>= 7) put(out, uint8_t(v) | 0x80);
    put(out, uint8_t(v));
}

void put_bits(std::vector<std::byte>& out, const uint64_t* v, size_t n, uint32_t width) {
    uint64_t acc = 0;
    uint32_t have = 0;
    for (size_t i = 0; i < n; ++i) {
        acc |= v[i] << have;
        for (have += width; have >= 8; have -= 8, acc >>= 8) put(out, uint8_t(acc));
    }
    if (have) put(out, uint8_t(acc));
}

bool get_bits(Reader& r, uint64_t* v, size_t n, uint32_t width) {
    const std::byte* p = r.raw((n * width + 7) / 8);
    if (!p) return false;
    uint64_t acc = 0, mask = (uint64_t(1) << width) - 1;
    uint32_t have = 0;
    for (size_t i = 0; i < n; ++i) {
        for (; have < width; have += 8) acc |= uint64_t(uint8_t(*p++)) << have;
        v[i] = acc & mask;
        acc >>= width;
        have -= width;
    }
    return true;
}

int64_t predict(const int64_t* seq, uint32_t j, int order) {
    if (order == 2 && j >= 2) return int64_t(2 * uint64_t(seq[j - 1]) - uint64_t(seq[j - 2]));
    return seq[j - 1];
}

// One field's run of a lane: the values already in the lane (at most two), then this block's.
struct Run {
    int64_t seq[2 + kBlock];
    uint32_t held, end;

    Run(const int64_t (&last)[2], uint64_t count, uint32_t m) : held(uint32_t(std::min<uint64_t>(count, 2))), end(held + m) {
        if (held == 2) seq[0] = last[1];
        if (held) seq[held - 1] = last[0];
    }
    // Where packed residuals start: a lane's first value is written whole.
    uint32_t packed_from() const { return held ? held : 1; }
    void keep(int64_t (&last)[2], int64_t& prev) const {
        last[0] = seq[end - 1];
        last[1] = end >= 2 ? seq[end - 2] : 0;
        prev = seq[end - 1];
    }
};

// Residuals of the run under one order of prediction; returns their bit width.
uint32_t residuals(const Run& run, int order, uint64_t* out) {
    uint64_t all = 0;
    for (uint32_t j = run.packed_from(); j < run.end; ++j) all |= out[j - run.packed_from()] = zig(run.seq[j] - predict(run.seq, j, order));
    return uint32_t(std::bit_width(all));
}

void put_field(std::vector<std::byte>& out, Run& run, int64_t prev) {
    if (!run.held) put_var(out, zig(run.seq[0] - prev));
    uint32_t n = run.end - run.packed_from();
    if (!n) return;
    uint64_t r2[kBlock], r1[kBlock];
    uint32_t w2 = residuals(run, 2, r2), w1 = residuals(run, 1, r1);
    bool first = w1 < w2;
    put(out, uint8_t((first ? w1 : w2) | (first ? 0x80 : 0)));
    put_bits(out, first ? r1 : r2, n, first ? w1 : w2);
}

bool get_field(Reader& r, Run& run, int64_t prev) {
    if (!run.held) run.seq[0] = plus(prev, unzig(r.var()));
    uint32_t n = run.end - run.packed_from();
    if (!n) return !r.failed();
    uint8_t h = r.u8();
    uint32_t width = h & 0x7F;
    uint64_t res[kBlock];
    if (r.failed() || width > kMaxWidth || !get_bits(r, res, n, width)) return false;
    int order = h & 0x80 ? 1 : 2;
    for (uint32_t j = run.packed_from(); j < run.end; ++j) run.seq[j] = plus(predict(run.seq, j, order), unzig(res[j - run.packed_from()]));
    return true;
}

void put_block(std::vector<std::byte>& out, State& s, uint32_t lane, std::span<const Sample> records) {
    uint32_t m = uint32_t(records.size());
    put(out, uint8_t(lane << 4 | (m - 1)));
    Lane& ln = s.lanes[lane];
    for (uint32_t f = 0; f < kFields; ++f) {
        if (!has(s, f)) continue;
        Run run(ln.last[f], ln.count, m);
        float step = step_of(f, s.position);
        for (uint32_t i = 0; i < m; ++i) run.seq[run.held + i] = quantize(records[i].*kMember[f], step);
        put_field(out, run, s.prev[f]);
        run.keep(ln.last[f], s.prev[f]);
    }
    ln.count += m;
}

bool get_block(Reader& r, State& s, Lanes& lanes, size_t& total) {
    uint8_t tag = r.u8();
    uint32_t lane = tag >> 4, m = (tag & 15u) + 1;
    if (r.failed() || lane >= kLanes || (total += m) > kMaxRecords) return false;
    Sample records[kBlock];
    Lane& ln = s.lanes[lane];
    for (uint32_t f = 0; f < kFields; ++f) {
        if (!has(s, f)) continue;
        Run run(ln.last[f], ln.count, m);
        if (!get_field(r, run, s.prev[f])) return false;
        float step = step_of(f, s.position);
        for (uint32_t i = 0; i < m; ++i) records[i].*kMember[f] = value(run.seq[run.held + i], step);
        run.keep(ln.last[f], s.prev[f]);
    }
    ln.count += m;
    lanes[lane].insert(lanes[lane].end(), records, records + m);
    return true;
}

} // namespace

float position_step(float zoom) { return 1.f / (64.f * (zoom > 0 && std::isfinite(zoom) ? zoom : 1.f)); }

float step_of(uint32_t field, float position) {
    constexpr float kSteps[kFields] = {0, 0, 1.f / 1024, 0.01f, 1.f / 2048, 1.f / 2048, 1.f / 2048};
    return field < 2 ? position : kSteps[field];
}

void begin(std::vector<std::byte>& out, State& s) {
    s = State{s.fields, {}, s.position};
    put(out, s.fields);
    std::byte p[4];
    std::memcpy(p, &s.position, 4);
    out.insert(out.end(), p, p + 4);
}

void append(std::vector<std::byte>& out, State& s, uint32_t lane, std::span<const Sample> records) {
    for (size_t at = 0; at < records.size(); at += kBlock) put_block(out, s, lane, records.subspan(at, std::min<size_t>(kBlock, records.size() - at)));
}

bool unpack(std::span<const std::byte> in, Lanes& lanes, State* end) {
    for (auto& l : lanes) l.clear();
    Reader r(in.data(), in.size());
    State s;
    s.fields = r.u8();
    s.position = r.get<float>();
    if (r.failed() || (s.fields & 0x80) || !(s.position > 0) || !std::isfinite(s.position)) return false;
    size_t total = 0;
    while (!r.done())
        if (!get_block(r, s, lanes, total)) return false;
    if (end) *end = s;
    return true;
}

Sample kept(const Sample& record, const State& s) {
    Sample out;
    for (uint32_t f = 0; f < kFields; ++f)
        if (has(s, f)) out.*kMember[f] = value(quantize(record.*kMember[f], step_of(f, s.position)), step_of(f, s.position));
    return out;
}

} // namespace pack

namespace {

// The outline's lanes. Polygon = left ++ before ++ reverse(right) ++ after.
enum OutlineLane : uint32_t { kLeft, kRight, kBefore, kAfter };

freehand::Options options(const Brush& b, bool last) {
    freehand::Options o;
    o.size = b.size;
    o.thinning = b.thinning;
    o.smoothing = b.smoothing;
    o.streamline = b.streamline;
    o.simulate_pressure = b.simulate_pressure != 0;
    o.last = last;
    return o;
}

pack::State pen_stream(const Pen& pen) {
    pack::State s;
    s.fields = uint8_t(pack::kPen | (pen.tilt ? pack::kAltitude | pack::kAzimuth : 0) | (pen.roll ? pack::kRoll : 0));
    s.position = pack::position_step(pen.zoom);
    return s;
}

pack::State point_stream(float position) {
    pack::State s;
    s.position = position;
    return s;
}

std::vector<Sample> records(std::span<const Vec2> pts) {
    std::vector<Sample> out(pts.size());
    for (size_t i = 0; i < pts.size(); ++i) out[i].x = pts[i].x, out[i].y = pts[i].y;
    return out;
}

std::vector<Vec2> polygon(const pack::Lanes& l) {
    std::vector<Vec2> out;
    out.reserve(l[0].size() + l[1].size() + l[2].size() + l[3].size());
    auto add = [&](auto from, auto to) {
        for (; from != to; ++from) out.push_back({from->x, from->y});
    };
    add(l[kLeft].begin(), l[kLeft].end());
    add(l[kBefore].begin(), l[kBefore].end());
    add(l[kRight].rbegin(), l[kRight].rend());
    add(l[kAfter].begin(), l[kAfter].end());
    return out;
}

struct Box {
    Vec2 lo{INFINITY, INFINITY}, hi{-INFINITY, -INFINITY};
    void add(std::span<const Vec2> pts) {
        for (const Vec2& v : pts) {
            lo = {std::min(lo.x, v.x), std::min(lo.y, v.y)};
            hi = {std::max(hi.x, v.x), std::max(hi.y, v.y)};
        }
    }
};

void set_bounds(World& w, Id id, const Box& b) {
    if (b.lo.x > b.hi.x) return;
    Placement pl = w.read<Placement>(id).value_or(Placement{});
    Vec3 lo{b.lo.x, b.lo.y, 0}, hi{b.hi.x, b.hi.y, 0};
    if (pl.bmin.x == lo.x && pl.bmin.y == lo.y && pl.bmax.x == hi.x && pl.bmax.y == hi.y) return;
    pl.bmin = lo;
    pl.bmax = hi;
    w.set(id, pl);
}

// The payload h, or the newest earlier version of it held here; exact says which.
const std::vector<std::byte>* newest_held(World& w, Hash128 h, bool& exact) {
    Payloads& p = w.payloads();
    exact = true;
    if (const auto* d = p.fetch(h, w.step_number())) return d;
    exact = false;
    for (int hops = 0; hops < 64 && (h = p.previous(h)); ++hops)
        if (const auto* d = p.get(h)) return d;
    return nullptr;
}

Hash128 store(World& w, const std::vector<std::byte>& bytes) { return w.payloads().put(bytes.data(), bytes.size(), w.step_number()); }

// Derived from the stroke's components and rebuilt from them when missing: a cache, not state.
struct Shaping {
    Shaping(const Brush& b, float position) : live(options(b, false)), packer(point_stream(position)) {}
    freehand::Live live;
    std::vector<Vec3> points;
    pack::State packer;
    std::vector<std::byte> bytes;
    size_t sealed[2] = {0, 0};
    size_t boxed[2] = {0, 0};
    Box settled;
};

// Per device: shaping of strokes drawn here, and unfinished strokes already handed on or reported.
struct Cache {
    std::unordered_map<uint64_t, std::unique_ptr<Shaping>> shaping;
    std::unordered_set<uint64_t> noted;
};

// The sealed blocks of an outline being drawn, when held here, so drawing goes on extending them.
std::unique_ptr<Shaping> resume(World& w, const Stroke& s, float position) {
    auto sh = std::make_unique<Shaping>(s.brush, position);
    const auto* d = s.outline ? w.payloads().fetch(s.outline, w.step_number()) : nullptr;
    pack::Lanes lanes;
    pack::State at;
    if (!d || !pack::unpack(*d, lanes, &at) || !lanes[kBefore].empty() || !lanes[kAfter].empty()) return sh;
    sh->bytes = *d;
    sh->packer = at;
    sh->sealed[0] = lanes[kLeft].size();
    sh->sealed[1] = lanes[kRight].size();
    return sh;
}

Vec3 point(const Sample& s) { return {s.x, s.y, s.pressure}; }

// Appends the stroke's pen samples from index `from` on: packed ones, then pending ones.
bool read_points(World& w, Id id, size_t from, std::vector<Vec3>& out) {
    const Samples* sm = w.get<Samples>(id);
    size_t sealed = sm ? sm->count : 0;
    if (from < sealed) {
        const auto* d = w.payloads().fetch(sm->packed, w.step_number());
        pack::Lanes lanes;
        if (!d || !pack::unpack(*d, lanes) || lanes[0].size() != sealed) {
            w.report("ink: saved samples of stroke %llx are missing", (unsigned long long)id.v);
            return false;
        }
        for (size_t k = from; k < sealed; ++k) out.push_back(point(lanes[0][k]));
    }
    if (const Input* in = w.get<Input>(id))
        for (size_t k = from > sealed ? from - sealed : 0; k < in->count; ++k) out.push_back(point(in->pts[k]));
    return true;
}

// Moves whole blocks of pending samples, or all of them, into the stroke's samples payload; old bytes stay its prefix.
bool seal_samples(World& w, Id id, bool all) {
    Samples sm = w.read<Samples>(id).value_or(Samples{});
    std::vector<std::byte> bytes;
    if (sm.packed) {
        const auto* d = w.payloads().fetch(sm.packed, w.step_number());
        if (!d) return false;
        bytes = *d;
    }
    {
        Mut<Input> in = w.write<Input>(id);
        uint32_t n = all ? in->count : in->count / pack::kBlock * pack::kBlock;
        if (!n) return true;
        if (!sm.packed) pack::begin(bytes, in->packer);
        pack::append(bytes, in->packer, 0, std::span<const Sample>(in->pts, n));
        std::copy(in->pts + n, in->pts + in->count, in->pts);
        in->count -= n;
        sm.count += n;
    }
    sm.packed = store(w, bytes);
    w.set(id, sm);
    return true;
}

// Settled points in whole blocks extend the outline payload, so a viewer receives only the new bytes.
void seal_outline(World& w, Id id, Shaping& sh, const std::span<const Vec2> (&sides)[2]) {
    bool grew = false;
    for (uint32_t side = 0; side < 2; ++side) {
        size_t whole = sides[side].size() > sh.sealed[side] ? (sides[side].size() - sh.sealed[side]) / pack::kBlock * pack::kBlock : 0;
        if (!whole) continue;
        if (sh.bytes.empty()) pack::begin(sh.bytes, sh.packer);
        pack::append(sh.bytes, sh.packer, side, records(sides[side].subspan(sh.sealed[side], whole)));
        sh.sealed[side] += whole;
        grew = true;
    }
    if (!grew) return;
    Hash128 h = store(w, sh.bytes);
    Mut<Stroke> s = w.write<Stroke>(id);
    s->outline = h;
    s->noutline = uint32_t(sh.sealed[0] + sh.sealed[1]);
}

// The points not in sealed blocks go live as the unsettled end.
void write_end(World& w, Id id, const Shaping& sh, const std::span<const Vec2> (&sides)[2], std::span<const Vec2> live, size_t split) {
    pack::State st = point_stream(sh.packer.position);
    std::vector<std::byte> bytes;
    pack::begin(bytes, st);
    for (uint32_t side = 0; side < 2; ++side) pack::append(bytes, st, side, records(sides[side].subspan(std::min(sh.sealed[side], sides[side].size()))));
    split = std::min(split, live.size());
    pack::append(bytes, st, kBefore, records(live.first(split)));
    pack::append(bytes, st, kAfter, records(live.subspan(split)));
    if (bytes.size() > kEndBytes) {
        w.report("ink: stroke %llx has an unsettled end of %zu bytes, more than it holds; frame skipped", (unsigned long long)id.v, bytes.size());
        return;
    }
    if (!w.has<Unsettled>(id)) w.set(id, Unsettled{});
    Mut<Unsettled> u = w.write<Unsettled>(id);
    size_t was = std::min<size_t>(u->size, kEndBytes);
    u->left = uint32_t(sh.sealed[0]);
    u->right = uint32_t(sh.sealed[1]);
    u->size = uint32_t(bytes.size());
    std::memcpy(u->bytes, bytes.data(), bytes.size());
    if (was > bytes.size()) std::memset(u->bytes + bytes.size(), 0, was - bytes.size());
}

void shape(World& w, Id id, Shaping& sh) {
    sh.live.frame(sh.points);
    std::span<const Vec2> sides[2] = {sh.live.settled_left(), sh.live.settled_right()};
    std::span<const Vec2> live = sh.live.live();
    if (live.empty()) return;
    seal_outline(w, id, sh, sides);
    write_end(w, id, sh, sides, live, sh.live.split());
    for (uint32_t side = 0; side < 2; ++side) {
        sh.settled.add(sides[side].subspan(std::min(sh.boxed[side], sides[side].size())));
        sh.boxed[side] = sides[side].size();
    }
    Box b = sh.settled;
    b.add(live);
    set_bounds(w, id, b);
}

bool same_points(std::span<const Vec2> a, std::span<const Vec2> b, const pack::State& s) {
    for (size_t i = 0; i < a.size(); ++i) {
        Sample p = pack::kept({a[i].x, a[i].y}, s), q = pack::kept({b[i].x, b[i].y}, s);
        if (p.x != q.x || p.y != q.y) return false;
    }
    return true;
}

// Where the sealed right side sits, reversed, in the finished polygon whose prefix is the sealed left; npos if it does not.
size_t sealed_right_at(std::span<const Vec2> poly, const Shaping& sh) {
    size_t nl = sh.sealed[0], nr = sh.sealed[1];
    std::span<const Vec2> left = sh.live.settled_left(), right = sh.live.settled_right();
    if (nl + nr > poly.size() || left.size() < nl || right.size() < nr || !same_points(left.first(nl), poly.first(nl), sh.packer)) return std::string::npos;
    std::vector<Vec2> reversed(right.rend() - long(nr), right.rend());
    size_t last = poly.size() - nr, first = std::max(nl, last > 64 ? last - 64 : 0);
    for (size_t k = last + 1; k-- > first;)
        if (same_points(reversed, poly.subspan(k, nr), sh.packer)) return k;
    return std::string::npos;
}

// The whole outline from every sample. The sealed blocks stay its prefix when the polygon keeps them; else it is packed anew.
void finish(World& w, Id id, Shaping& sh, Stroke s) {
    std::vector<Vec2> poly = freehand::outline(sh.points, options(s.brush, true));
    size_t at = sh.bytes.empty() ? std::string::npos : sealed_right_at(poly, sh);
    if (at == std::string::npos) {
        sh.bytes.clear();
        sh.sealed[0] = sh.sealed[1] = 0;
        at = poly.size();
    }
    if (sh.bytes.empty()) pack::begin(sh.bytes, sh.packer);
    std::span<const Vec2> all(poly);
    pack::append(sh.bytes, sh.packer, kBefore, records(all.subspan(sh.sealed[0], at - sh.sealed[0])));
    pack::append(sh.bytes, sh.packer, kAfter, records(all.subspan(std::min(poly.size(), at + sh.sealed[1]))));
    s.outline = store(w, sh.bytes);
    s.noutline = uint32_t(poly.size());
    s.complete = 1;
    w.set(id, s);
    Box b;
    b.add(poly);
    set_bounds(w, id, b);
    w.remove<Unsettled>(id);
    w.remove<LiveSync>(id);
    w.remove<Input>(id);
    w.remove<Unfinished>(id);
}

void step_stroke(World& w, Id id, Cache& cache) {
    const Stroke* s = w.get<Stroke>(id);
    if (!s || s->complete) return;
    Stroke stroke = *s;
    const Input* in = w.get<Input>(id);
    bool ending = in->ending != 0;
    std::unique_ptr<Shaping>& sh = cache.shaping[id.v];
    if (!sh) sh = resume(w, stroke, in->packer.position);
    size_t before = sh->points.size();
    if (!read_points(w, id, before, sh->points) || !seal_samples(w, id, ending)) return;
    if (ending) {
        finish(w, id, *sh, stroke);
        cache.shaping.erase(id.v);
        return;
    }
    if (sh->points.size() != before) shape(w, id, *sh);
    Mut<Input> mi = w.write<Input>(id);
    mi->shaped = uint32_t(sh->points.size());
    mi->shaped_step = w.step_number();
}

size_t recorded(World& w, Id id) {
    const Samples* sm = w.get<Samples>(id);
    const Input* in = w.get<Input>(id);
    return (sm ? sm->count : 0) + (in ? in->count : 0);
}

enum class Held { Yes, Missing, None };

// The stroke's saved samples as points, when this device holds them.
Held saved_points(World& w, Id id, std::vector<Vec3>& out, float& position) {
    const Samples* sm = w.get<Samples>(id);
    if (!sm || !sm->packed || !sm->count) return Held::None;
    const auto* d = w.payloads().fetch(sm->packed, w.step_number());
    pack::Lanes lanes;
    pack::State at;
    if (!d || !pack::unpack(*d, lanes, &at)) return Held::Missing;
    for (const Sample& p : lanes[0]) out.push_back(point(p));
    position = at.position;
    return Held::Yes;
}

void note(World& w, Cache& cache, Id id, const char* what) {
    if (cache.noted.insert(id.v).second) w.report("ink: unfinished stroke %llx %s", (unsigned long long)id.v, what);
}

// An unfinished stroke this device owns and is not drawing: finished from its samples here, else by the node, which keeps them.
void recover_stroke(World& w, Id id, Cache& cache) {
    Stroke s = *w.get<Stroke>(id);
    std::vector<Vec3> points;
    float position = pack::position_step(1);
    Held held = saved_points(w, id, points, position);
    if (held == Held::Yes) {
        std::unique_ptr<Shaping> sh = resume(w, s, position);
        sh->points = std::move(points);
        sh->live.frame(sh->points);
        finish(w, id, *sh, s);
        return;
    }
    bool is_node = !w.follows_registry();
    if (!is_node) {
        if (cache.noted.count(id.v)) return;
        w.move_to(id, kNodeDevice);
        return note(w, cache, id, "has no samples on this device; handed to the node to finish");
    }
    if (held == Held::Missing) return note(w, cache, id, "waits for its saved samples");
    w.report("ink: unfinished stroke %llx has no samples anywhere; removed", (unsigned long long)id.v);
    w.destroy(id);
}

} // namespace

void register_types(World& w) {
    w.component<Stroke>(Storage::Table);
    w.component<Samples>(Storage::Sparse);
    w.component<Unsettled>(Storage::Sparse, kTypeNoSave);
    w.component<Input>(Storage::Sparse, kTypeNoSync | kTypeNoSave | kTypeNoCopy);
    w.component<Unfinished>(Storage::Sparse);
}

void install(World& w) {
    if (w.has_system("dv.ink.shape")) return;
    auto cache = std::make_shared<Cache>();
    w.system("dv.ink.shape", [cache](World& w) {
        std::vector<Id> ids;
        w.query<const Unfinished>().each([&](Id id, const Unfinished&) { ids.push_back(id); });
        for (Id id : ids) {
            if (!w.has<Stroke>(id) || authority_of(w, id).device != w.device()) continue;
            if (w.has<Input>(id)) step_stroke(w, id, *cache);
            else recover_stroke(w, id, *cache);
        }
        std::erase_if(cache->shaping, [&](const auto& e) { return !w.has<Input>(Id(e.first)); });
        std::erase_if(cache->noted, [&](uint64_t v) { return !w.has<Unfinished>(Id(v)); });
    });
}

Id create(World& w, std::span<const Sample> samples, const Brush& brush, const Pen& pen, const Placement& at, Id parent) {
    Id id = w.create(parent);
    w.set(id, at);
    pack::State st = pen_stream(pen);
    Shaping sh(brush, st.position);
    std::vector<Sample> kept;
    for (const Sample& p : samples) kept.push_back(pack::kept(p, st)), sh.points.push_back(point(kept.back()));
    std::vector<std::byte> bytes;
    pack::begin(bytes, st);
    pack::append(bytes, st, 0, kept);
    w.set(id, Samples{store(w, bytes), uint32_t(kept.size())});
    Stroke s;
    s.brush = brush;
    finish(w, id, sh, s);
    return id;
}

Id begin(World& w, const Brush& brush, const Pen& pen, const Placement& at, Id parent) {
    Id id = w.create(parent);
    w.set(id, at);
    Stroke s;
    s.brush = brush;
    w.set(id, s);
    w.add<Unfinished>(id);
    w.set(id, Unsettled{});
    w.set(id, LiveSync{120, 0});
    Input in;
    in.shaped_step = w.step_number();
    in.packer = pen_stream(pen);
    w.set(id, in);
    return id;
}

void add(World& w, Id stroke, std::span<const Sample> pts) {
    if (!w.has<Input>(stroke)) {
        if (!pts.empty()) w.report("ink: %zu samples for %llx, which is not being drawn here, were ignored", pts.size(), (unsigned long long)stroke.v);
        return;
    }
    while (!pts.empty()) {
        size_t n;
        {
            Mut<Input> in = w.write<Input>(stroke);
            n = std::min<size_t>(kPending - in->count, pts.size());
            for (size_t i = 0; i < n; ++i) in->pts[in->count + i] = pack::kept(pts[i], in->packer);
            in->count += uint32_t(n);
        }
        pts = pts.subspan(n);
        if (w.get<Input>(stroke)->count == kPending && !seal_samples(w, stroke, false)) {
            w.report("ink: stroke %llx could not keep %zu samples; its saved samples are missing", (unsigned long long)stroke.v, pts.size());
            return;
        }
    }
    const Input* in = w.get<Input>(stroke);
    if (!in->reported && recorded(w, stroke) > in->shaped && w.step_number() > in->shaped_step + 2) {
        w.write<Input>(stroke)->reported = 1;
        w.report("ink: stroke %llx is not being shaped (its system is disabled or replaced, or another device has authority); its samples are kept",
                 (unsigned long long)stroke.v);
    }
}

void end(World& w, Id stroke) {
    if (w.has<Input>(stroke)) w.write<Input>(stroke)->ending = 1;
}

namespace {

// The unsettled end after the held sealed blocks; points those blocks already have are skipped.
void attach_end(pack::Lanes& lanes, const Unsettled& u) {
    pack::Lanes end;
    if (u.size > kEndBytes || !pack::unpack({reinterpret_cast<const std::byte*>(u.bytes), u.size}, end)) return;
    uint32_t base[2] = {u.left, u.right};
    for (uint32_t side = 0; side < 2; ++side) {
        size_t skip = std::min(end[side].size(), lanes[side].size() > base[side] ? lanes[side].size() - base[side] : size_t(0));
        lanes[side].insert(lanes[side].end(), end[side].begin() + long(skip), end[side].end());
    }
    lanes[kBefore] = std::move(end[kBefore]);
    lanes[kAfter] = std::move(end[kAfter]);
}

} // namespace

std::vector<Vec2> outline(World& w, Id stroke) {
    const Stroke* s = w.get<Stroke>(stroke);
    if (!s) return {};
    bool complete = s->complete != 0, exact = false;
    pack::Lanes lanes;
    if (const auto* d = s->outline ? newest_held(w, s->outline, exact) : nullptr; d && !pack::unpack(*d, lanes)) exact = false;
    if (!(complete && exact))
        if (const Unsettled* u = w.get<Unsettled>(stroke)) attach_end(lanes, *u);
    return polygon(lanes);
}

std::vector<Sample> samples(World& w, Id stroke) {
    std::vector<Sample> out;
    if (const Samples* sm = w.get<Samples>(stroke); sm && sm->packed) {
        const auto* d = w.payloads().fetch(sm->packed, w.step_number());
        pack::Lanes lanes;
        if (!d || !pack::unpack(*d, lanes)) return out;
        out = std::move(lanes[0]);
    }
    if (const Input* in = w.get<Input>(stroke)) out.insert(out.end(), in->pts, in->pts + in->count);
    return out;
}

} // namespace dv::ink
