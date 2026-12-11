#include "davinci/lib/ink.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <memory>
#include <unordered_map>
#include <unordered_set>

#include "davinci/lib/freehand.hpp"
#include "davinci/lib/interact.hpp"
#include "davinci/payloads.hpp"

namespace dv::ink {

namespace {

constexpr float kStepsPerPoint = 64;
constexpr float kMinZoom = 1.f / 1024, kMaxZoom = 65536;
constexpr float kPressureStep = 1.f / 1024, kTimeStep = 0.01f, kAngleStep = 1.f / 2048;
// The library's live rate for a stroke being drawn; code may set its own.
constexpr float kLiveHz = 60;
// How far from the end the finished polygon is searched for the sealed right side; the start cap is shorter.
constexpr size_t kCapSearch = 64;
// How long an unfinished stroke's iPad may be away before the node takes the stroke home and finishes it.
constexpr float kOrphanSeconds = 30;
// Records an unsettled end decodes to at most: two fields and a block tag per 16 records need 3 bytes.
constexpr size_t kEndRecords = size_t(kEndBytes) * packed::kBlock / 3;
// What a stroke being drawn has already reported, once each.
constexpr uint32_t kSaidUnshaped = 1, kSaidEndTooBig = 2, kSaidBadSample = 4;

// The outline's lanes. Polygon = left ++ before ++ reverse(right) ++ after.
enum OutlineLane : uint32_t { kLeft, kRight, kBefore, kAfter };
using Points = std::vector<Vec2>[packed::kLanes];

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

packed::State pen_stream(const Pen& pen) {
    packed::State s;
    s.fields = uint8_t(kPenFields | (pen.tilt ? kAltitude | kAzimuth : 0) | (pen.roll ? kRoll : 0));
    s.step = position_step(pen.zoom);
    return s;
}

packed::State point_stream(float step) {
    packed::State s;
    s.fields = kPointFields;
    s.step = step;
    return s;
}

// Outline points from a stream that holds exactly positions; nothing when it is not one.
bool unpack_points(std::span<const std::byte> bytes, Points& lanes, packed::State* end = nullptr, size_t limit = packed::kMaxRecords) {
    packed::State at;
    if (packed::unpack(bytes, point_schema(), lanes, &at, limit) && at.fields == kPointFields) {
        if (end) *end = at;
        return true;
    }
    for (auto& lane : lanes) lane.clear();
    return false;
}

std::vector<Vec2> polygon(const Points& l) {
    std::vector<Vec2> out;
    out.reserve(l[kLeft].size() + l[kRight].size() + l[kBefore].size() + l[kAfter].size());
    out.insert(out.end(), l[kLeft].begin(), l[kLeft].end());
    out.insert(out.end(), l[kBefore].begin(), l[kBefore].end());
    out.insert(out.end(), l[kRight].rbegin(), l[kRight].rend());
    out.insert(out.end(), l[kAfter].begin(), l[kAfter].end());
    return out;
}

Hash128 store(World& w, const std::vector<std::byte>& bytes) { return w.payloads().put(bytes.data(), bytes.size(), w.step_number()); }

void say(World& w, Id id, uint32_t what, const char* text) {
    if (!w.has<Input>(id) || (w.get<Input>(id)->reported & what)) return;
    w.write<Input>(id)->reported |= what;
    w.report("ink: stroke %llx %s", (unsigned long long)id.v, text);
}

// Derived from the stroke's components and rebuilt from them when missing: a cache, not state.
struct Shaping {
    Shaping(const Brush& b, float step) : live(options(b, false)), packer(point_stream(step)) {}
    freehand::Live live;
    std::vector<Vec3> points;
    packed::State packer;
    std::vector<std::byte> bytes;
    size_t sealed[2] = {0, 0};
};

// Per device: shaping of strokes drawn here, and unfinished strokes already handed on, taken or reported.
struct Cache {
    std::unordered_map<uint64_t, std::unique_ptr<Shaping>> shaping;
    std::unordered_set<uint64_t> noted;
};

// The sealed blocks of an outline being drawn, when held here, so shaping goes on extending them.
std::unique_ptr<Shaping> resume(World& w, const Stroke& s, float step) {
    auto sh = std::make_unique<Shaping>(s.brush, step);
    const auto* d = s.outline ? w.payloads().fetch(s.outline, w.step_number()) : nullptr;
    Points lanes;
    packed::State at;
    if (!d || !unpack_points(*d, lanes, &at) || !lanes[kBefore].empty() || !lanes[kAfter].empty()) return sh;
    sh->bytes = *d;
    sh->packer = at;
    sh->sealed[kLeft] = lanes[kLeft].size();
    sh->sealed[kRight] = lanes[kRight].size();
    return sh;
}

Vec3 point(const Sample& s) { return {s.x, s.y, s.pressure}; }

// Pen samples from a samples payload, and the stream they were packed in; false when it is not a pen stream.
bool unpack_samples(const std::vector<std::byte>& bytes, std::vector<Sample>& out, packed::State& at) {
    std::vector<Sample> lanes[packed::kLanes];
    if (!packed::unpack(bytes, sample_schema(), lanes, &at) || (at.fields & kPenFields) != kPenFields) return false;
    out = std::move(lanes[0]);
    return true;
}

bool unpack_samples(const std::vector<std::byte>& bytes, std::vector<Sample>& out, float& step) {
    packed::State at;
    if (!unpack_samples(bytes, out, at)) return false;
    step = at.step;
    return true;
}

enum class Held { Yes, Missing, None };

// The stroke's own packed samples, decoded with their stream, when held here; none when it has none.
Held saved_samples(World& w, const Stroke& s, std::vector<Sample>& out, packed::State& stream) {
    if (!s.samples || !s.nsamples) return Held::None;
    const auto* d = w.payloads().fetch(s.samples, w.step_number());
    std::vector<Sample> got;
    if (!d || !unpack_samples(*d, got, stream) || got.size() != s.nsamples) return Held::Missing;
    out = std::move(got);
    return Held::Yes;
}

Held saved_samples(World& w, const Stroke& s, std::vector<Sample>& out, float& step) {
    packed::State stream;
    Held held = saved_samples(w, s, out, stream);
    if (held == Held::Yes) step = stream.step;
    return held;
}

// The newest version of the stroke's samples held here; `s` then names that version.
Held newest_samples(World& w, Stroke& s, std::vector<Sample>& out, float& step) {
    if (!s.samples || !s.nsamples) return Held::None;
    Hash128 version;
    const auto* d = w.payloads().newest_held(s.samples, w.step_number(), true, version);
    std::vector<Sample> got;
    bool fits = d && unpack_samples(*d, got, step) && (version == s.samples ? got.size() == s.nsamples : got.size() < s.nsamples);
    if (!fits) return Held::Missing;
    s.samples = version;
    s.nsamples = uint32_t(got.size());
    out = std::move(got);
    return Held::Yes;
}

uint32_t pending(const Input& in) { return std::min(in.count, kPending); }

// Appends the stroke's pen samples from index `from` on: packed ones, then pending ones.
bool read_points(World& w, Id id, size_t from, std::vector<Vec3>& out) {
    Stroke s = *w.get<Stroke>(id);
    if (from < s.nsamples) {
        std::vector<Sample> saved;
        float step;
        if (saved_samples(w, s, saved, step) != Held::Yes) {
            w.report("ink: saved samples of stroke %llx are missing", (unsigned long long)id.v);
            return false;
        }
        for (size_t k = from; k < saved.size(); ++k) out.push_back(point(saved[k]));
    }
    const Input* in = w.get<Input>(id);
    for (size_t k = from > s.nsamples ? from - s.nsamples : 0; k < pending(*in); ++k) out.push_back(point(in->pts[k]));
    return true;
}

// Seals whole blocks of pending samples, or all, into the samples payload; old bytes stay a prefix.
bool seal_samples(World& w, Id id, bool all) {
    Stroke s = *w.get<Stroke>(id);
    std::vector<std::byte> bytes;
    if (s.samples) {
        const auto* d = w.payloads().fetch(s.samples, w.step_number());
        if (!d) return false;
        bytes = *d;
    }
    {
        Mut<Input> in = w.write<Input>(id);
        uint32_t n = uint32_t(all ? pending(*in) : packed::whole_blocks(pending(*in)));
        if (!n) return true;
        if (!s.samples) packed::begin(bytes, in->packer);
        if (!packed::append(bytes, in->packer, sample_schema(), 0, in->pts, n)) return false;
        std::copy(in->pts + n, in->pts + pending(*in), in->pts);
        in->count = pending(*in) - n;
        s.nsamples += n;
    }
    s.samples = store(w, bytes);
    w.set(id, s);
    return true;
}

// Settled points in whole blocks extend the outline payload, so a viewer receives only the new bytes.
void seal_outline(World& w, Id id, Shaping& sh, const std::span<const Vec2> (&sides)[2]) {
    bool grew = false;
    for (uint32_t side : {kLeft, kRight}) {
        size_t fresh = sides[side].size() > sh.sealed[side] ? sides[side].size() - sh.sealed[side] : 0;
        size_t whole = packed::whole_blocks(fresh);
        if (!whole) continue;
        if (sh.bytes.empty()) packed::begin(sh.bytes, sh.packer);
        if (!packed::append(sh.bytes, sh.packer, point_schema(), side, sides[side].subspan(sh.sealed[side], whole))) continue;
        sh.sealed[side] += whole;
        grew = true;
    }
    if (!grew) return;
    Hash128 h = store(w, sh.bytes);
    Mut<Stroke> s = w.write<Stroke>(id);
    s->outline = h;
    s->noutline = uint32_t(sh.sealed[kLeft] + sh.sealed[kRight]);
}

// The points not in sealed blocks go live as the unsettled end.
void write_end(World& w, Id id, const Shaping& sh, const std::span<const Vec2> (&sides)[2], std::span<const Vec2> live, size_t split) {
    packed::State st = point_stream(sh.packer.step);
    std::vector<std::byte> bytes;
    packed::begin(bytes, st);
    split = std::min(split, live.size());
    std::span<const Vec2> lanes[packed::kLanes] = {sides[kLeft].subspan(std::min(sh.sealed[kLeft], sides[kLeft].size())),
                                                  sides[kRight].subspan(std::min(sh.sealed[kRight], sides[kRight].size())), live.first(split), live.subspan(split)};
    for (uint32_t lane = 0; lane < packed::kLanes; ++lane)
        if (!packed::append(bytes, st, point_schema(), lane, lanes[lane])) return;
    if (bytes.size() > kEndBytes) return say(w, id, kSaidEndTooBig, "has an unsettled end larger than it holds; frames are skipped");
    if (!w.has<Unsettled>(id)) w.set(id, Unsettled{});
    Mut<Unsettled> u = w.write<Unsettled>(id);
    size_t was = std::min<size_t>(u->size, kEndBytes);
    std::fill(std::begin(u->follows), std::end(u->follows), 0u);
    u->follows[kLeft] = uint32_t(sh.sealed[kLeft]);
    u->follows[kRight] = uint32_t(sh.sealed[kRight]);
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
}

bool same_points(std::span<const Vec2> a, std::span<const Vec2> b, const packed::State& s) {
    for (size_t i = 0; i < a.size(); ++i) {
        bool ok_a, ok_b;
        Vec2 p = packed::kept(point_schema(), s, a[i], ok_a), q = packed::kept(point_schema(), s, b[i], ok_b);
        if (!ok_a || !ok_b || p.x != q.x || p.y != q.y) return false;
    }
    return true;
}

constexpr size_t kNotFound = SIZE_MAX;

// Where the reversed sealed right side sits in the finished polygon; kNotFound if absent.
size_t sealed_right_at(std::span<const Vec2> poly, const Shaping& sh) {
    size_t nl = sh.sealed[kLeft], nr = sh.sealed[kRight];
    std::span<const Vec2> left = sh.live.settled_left(), right = sh.live.settled_right();
    bool fits = nl + nr <= poly.size() && left.size() >= nl && right.size() >= nr;
    if (!fits || !same_points(left.first(nl), poly.first(nl), sh.packer)) return kNotFound;
    std::vector<Vec2> reversed(right.rend() - long(nr), right.rend());
    size_t last = poly.size() - nr;
    size_t first = std::max(nl, last > kCapSearch ? last - kCapSearch : 0);
    for (size_t k = last + 1; k-- > first;)
        if (same_points(reversed, poly.subspan(k, nr), sh.packer)) return k;
    return kNotFound;
}

// The library's live sync goes with the drawing; a policy code set on the stroke stays.
void end_live(World& w, Id id) {
    const LiveSync* ls = w.get<LiveSync>(id);
    if (ls && ls->rate_hz == kLiveHz && ls->precision == 0 && !ls->types && !ls->viewers) w.remove<LiveSync>(id);
}

// The stroke's shape is final; nothing of the drawing stays.
void settle(World& w, Id id, Stroke s) {
    s.complete = 1;
    w.set(id, s);
    end_live(w, id);
    w.remove<Unsettled>(id);
    w.remove<Input>(id);
    w.remove<Unfinished>(id);
}

// The whole outline from every sample, the sealed blocks kept as its prefix when they still fit.
void finish(World& w, Id id, Shaping& sh) {
    if (sh.points.empty()) {
        w.destroy(id);
        return;
    }
    Stroke s = *w.get<Stroke>(id);
    std::vector<Vec2> poly = freehand::outline(sh.points, options(s.brush, true));
    size_t at = sh.bytes.empty() ? kNotFound : sealed_right_at(poly, sh);
    if (at == kNotFound) {
        sh.bytes.clear();
        sh.sealed[kLeft] = sh.sealed[kRight] = 0;
        at = poly.size();
    }
    if (sh.bytes.empty()) packed::begin(sh.bytes, sh.packer);
    std::span<const Vec2> all(poly);
    packed::append(sh.bytes, sh.packer, point_schema(), kBefore, all.subspan(sh.sealed[kLeft], at - sh.sealed[kLeft]));
    packed::append(sh.bytes, sh.packer, point_schema(), kAfter, all.subspan(std::min(poly.size(), at + sh.sealed[kRight])));
    s.outline = store(w, sh.bytes);
    s.noutline = uint32_t(poly.size());
    settle(w, id, s);
}

// The stroke as drawn here, from the newest outline held and its live end; true when exact.
bool drawn(World& w, Id stroke, bool ask, Points& lanes, float* step = nullptr) {
    const Stroke* s = w.get<Stroke>(stroke);
    if (!s) return false;
    bool complete = s->complete != 0, exact = !s->outline;
    packed::State at;
    if (s->outline) {
        Hash128 version;
        const auto* d = w.payloads().newest_held(s->outline, w.step_number(), ask, version);
        exact = d && unpack_points(*d, lanes, &at) && version == s->outline;
    }
    if (!complete || !exact) {
        const Unsettled* u = w.get<Unsettled>(stroke);
        Points end;
        if (u && u->size <= kEndBytes && unpack_points({reinterpret_cast<const std::byte*>(u->bytes), u->size}, end, &at, kEndRecords))
            packed::join(lanes, end, u->follows);
    }
    if (step) *step = at.step;
    return exact;
}

// With no samples to shape from, what is drawn here becomes final; false if nothing is.
bool finish_as_drawn(World& w, Id id) {
    Points lanes;
    float step = 0;
    drawn(w, id, true, lanes, &step);
    size_t points = 0;
    for (const auto& lane : lanes) points += lane.size();
    if (!points) return false;
    packed::State st = point_stream(step);
    std::vector<std::byte> bytes;
    packed::begin(bytes, st);
    for (uint32_t lane = 0; lane < packed::kLanes; ++lane)
        if (!packed::append(bytes, st, point_schema(), lane, std::span<const Vec2>(lanes[lane]))) return false;
    Stroke s = *w.get<Stroke>(id);
    s.outline = store(w, bytes);
    s.noutline = uint32_t(points);
    s.samples = {};
    s.nsamples = 0;
    settle(w, id, s);
    return true;
}

void step_stroke(World& w, Id id, Cache& cache) {
    const Stroke* s = w.get<Stroke>(id);
    if (!s || s->complete) return;
    const Input* in = w.get<Input>(id);
    bool ending = in->ending != 0;
    std::unique_ptr<Shaping>& sh = cache.shaping[id.v];
    if (!sh) sh = resume(w, *s, in->packer.step);
    // A settled pen value changed a shaped sample; freehand takes only new points after an unchanged prefix, so it starts over.
    bool resettled = in->shaped < sh->points.size();
    if (resettled) {
        sh->points.resize(in->shaped);
        sh->live.reset();
    }
    size_t before = sh->points.size();
    if (!read_points(w, id, before, sh->points) || !seal_samples(w, id, ending)) return;
    if (ending) {
        finish(w, id, *sh);
        cache.shaping.erase(id.v);
        return;
    }
    if (sh->points.size() != before || resettled) shape(w, id, *sh);
    Mut<Input> mi = w.write<Input>(id);
    mi->shaped = uint32_t(sh->points.size());
    mi->shaped_step = w.step_number();
}

void note(World& w, Cache& cache, Id id, const char* what) {
    if (cache.noted.insert(id.v).second) w.report("ink: unfinished stroke %llx %s", (unsigned long long)id.v, what);
}

bool is_node(World& w) { return !w.follows_registry(); }

// Finishes an unfinished stroke this device owns but does not draw, or hands it to the node.
void recover_stroke(World& w, Id id, Cache& cache) {
    Stroke s = *w.get<Stroke>(id);
    std::vector<Sample> saved;
    float step = position_step(1);
    Held held = is_node(w) ? newest_samples(w, s, saved, step) : saved_samples(w, s, saved, step);
    if (held == Held::Yes) {
        if (s.samples != w.get<Stroke>(id)->samples) w.set(id, s);
        std::unique_ptr<Shaping> sh = resume(w, s, step);
        for (const Sample& p : saved) sh->points.push_back(point(p));
        sh->live.frame(sh->points);
        return finish(w, id, *sh);
    }
    if (!is_node(w)) {
        if (cache.noted.count(id.v)) return;
        w.move(id, kNodeDevice);
        return note(w, cache, id, "has no samples on this device; handed to the node to finish");
    }
    if (finish_as_drawn(w, id)) return w.report("ink: unfinished stroke %llx has no samples on the node; finished as drawn", (unsigned long long)id.v);
    if (s.samples || s.outline) return note(w, cache, id, "names payloads the node does not hold and draws nothing; kept as it is");
    w.report("ink: unfinished stroke %llx has nothing drawn anywhere; removed", (unsigned long long)id.v);
    w.destroy(id);
}

// On the node: a stroke whose iPad is away too long moves home, then is finished.
void take_orphan(World& w, Id id, Cache& cache, const std::unordered_map<uint16_t, uint64_t>& away_since) {
    auto it = away_since.find(authority_of(w, id).device);
    if (it == away_since.end() || cache.noted.count(id.v)) return;
    if (double(w.board_step() - it->second) < double(kOrphanSeconds) * double(steps_per_second(w))) return;
    w.move(id, kNodeDevice);
    note(w, cache, id, "was left by an iPad that went away; it moves home to the node to be finished");
}

std::unordered_map<uint16_t, uint64_t> away_devices(World& w) {
    std::unordered_map<uint16_t, uint64_t> out;
    w.query<const Connection>().each([&](Id, const Connection& c) {
        if (!c.connected) out[c.device] = c.last_seen_step;
    });
    return out;
}

} // namespace

const packed::Schema& sample_schema() {
    static const packed::Schema s = packed::schema_of<Sample>({{offsetof(Sample, x), 0},
                                                               {offsetof(Sample, y), 0},
                                                               {offsetof(Sample, pressure), kPressureStep},
                                                               {offsetof(Sample, t), kTimeStep},
                                                               {offsetof(Sample, altitude), kAngleStep},
                                                               {offsetof(Sample, azimuth), kAngleStep},
                                                               {offsetof(Sample, roll), kAngleStep}});
    return s;
}

const packed::Schema& point_schema() {
    static const packed::Schema s = packed::schema_of<Vec2>({{0, 0}, {sizeof(float), 0}});
    return s;
}

float position_step(float zoom) {
    float z = std::isfinite(zoom) && zoom > 0 ? zoom : 1.f;
    return 1.f / (kStepsPerPoint * std::clamp(z, kMinZoom, kMaxZoom));
}

void register_types(World& w) {
    w.component<Stroke>(Storage::Table);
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
        std::unordered_map<uint16_t, uint64_t> away;
        if (is_node(w) && !ids.empty()) away = away_devices(w);
        for (Id id : ids) {
            if (!w.has<Stroke>(id)) continue;
            if (authority_of(w, id).device != w.device()) {
                if (is_node(w)) take_orphan(w, id, *cache, away);
                continue;
            }
            if (w.has<Input>(id)) step_stroke(w, id, *cache);
            else recover_stroke(w, id, *cache);
        }
        std::erase_if(cache->shaping, [&](const auto& e) { return !w.has<Input>(Id(e.first)); });
        std::erase_if(cache->noted, [&](uint64_t v) { return !w.has<Unfinished>(Id(v)); });
    });
}

namespace {

// A new stroke element, which erasers may erase with no agent code.
Id new_stroke(World& w, const Placement& at, Id parent) {
    Id id = w.create(parent);
    w.set(id, at);
    w.set(id, input::Erasable{});
    return id;
}

// The stroke becomes these samples, kept to the stream's steps, and its whole outline; with none it is destroyed.
void shape_from(World& w, Id id, const Brush& brush, packed::State st, std::span<const Sample> samples) {
    Shaping sh(brush, st.step);
    std::vector<Sample> kept;
    for (const Sample& p : samples) {
        bool ok;
        Sample k = packed::kept(sample_schema(), st, p, ok);
        if (!ok) continue;
        kept.push_back(k);
        sh.points.push_back(point(k));
    }
    std::vector<std::byte> bytes;
    packed::begin(bytes, st);
    packed::append(bytes, st, sample_schema(), 0, std::span<const Sample>(kept));
    Stroke s;
    s.brush = brush;
    s.samples = kept.empty() ? Hash128{} : store(w, bytes);
    s.nsamples = uint32_t(kept.size());
    w.set(id, s);
    finish(w, id, sh);
}

// Steps of the searches for where a pen segment is nearest the cut and where it crosses the cut's edge.
constexpr int kNearestSteps = 48, kEdgeSteps = 32;

double distance_to_segment(Vec2 p, Vec2 a, Vec2 b) {
    double dx = double(b.x) - a.x, dy = double(b.y) - a.y, len2 = dx * dx + dy * dy;
    double t = len2 > 0 ? std::clamp(((double(p.x) - a.x) * dx + (double(p.y) - a.y) * dy) / len2, 0.0, 1.0) : 0.0;
    double ex = double(p.x) - (a.x + t * dx), ey = double(p.y) - (a.y + t * dy);
    return std::sqrt(ex * ex + ey * ey);
}

Sample between(const Sample& p, const Sample& q, float t) {
    auto mix = [t](float a, float b) { return a + (b - a) * t; };
    return {mix(p.x, q.x), mix(p.y, q.y), mix(p.pressure, q.pressure), mix(p.t, q.t), mix(p.altitude, q.altitude), mix(p.azimuth, q.azimuth), mix(p.roll, q.roll)};
}

// A capsule around the eraser's path, in the stroke's own space.
struct Capsule {
    Vec2 a, b;
    float radius;
    double gap(const Sample& s) const { return distance_to_segment({s.x, s.y}, a, b) - radius; }
    bool holds(const Sample& s) const { return gap(s) < 0; }
};

// Where along p..q the distance to the capsule is least; it is convex there, so a ternary search finds it.
float nearest(const Capsule& c, const Sample& p, const Sample& q) {
    float lo = 0, hi = 1;
    for (int i = 0; i < kNearestSteps; ++i) {
        float m1 = lo + (hi - lo) / 3, m2 = hi - (hi - lo) / 3;
        if (c.gap(between(p, q, m1)) < c.gap(between(p, q, m2))) hi = m2;
        else lo = m1;
    }
    return (lo + hi) / 2;
}

// Where between t_out (outside) and t_in (inside) the path crosses the capsule's edge.
float edge(const Capsule& c, const Sample& p, const Sample& q, float t_out, float t_in) {
    for (int i = 0; i < kEdgeSteps; ++i) {
        float m = (t_out + t_in) / 2;
        (c.holds(between(p, q, m)) ? t_in : t_out) = m;
    }
    return t_out;
}

// The runs of the pen path outside the capsule, each ending where the path crosses its edge; `touched` when any part was inside.
std::vector<std::vector<Sample>> outside(std::span<const Sample> pts, const Capsule& c, bool& touched) {
    std::vector<std::vector<Sample>> runs(1);
    touched = false;
    auto leave = [&](const Sample& p, const Sample& q, float t_out, float t_in) {
        runs.back().push_back(between(p, q, edge(c, p, q, t_out, t_in)));
        runs.emplace_back();
        touched = true;
    };
    auto enter = [&](const Sample& p, const Sample& q, float t_in, float t_out) { runs.back().push_back(between(p, q, edge(c, p, q, t_out, t_in))); };
    for (size_t i = 0; i < pts.size(); ++i) {
        bool in = c.holds(pts[i]);
        if (i > 0) {
            const Sample &p = pts[i - 1], &q = pts[i];
            bool was_in = c.holds(p);
            if (!was_in && in) leave(p, q, 0, 1);
            else if (was_in && !in) enter(p, q, 0, 1);
            else if (!was_in && !in) {
                float t = nearest(c, p, q);
                if (c.holds(between(p, q, t))) {
                    leave(p, q, 0, t);
                    enter(p, q, t, 1);
                }
            }
        }
        if (!in) runs.back().push_back(pts[i]);
        else touched = true;
    }
    std::erase_if(runs, [](const auto& r) { return r.empty(); });
    return runs;
}

} // namespace

Id create(World& w, std::span<const Sample> samples, const Brush& brush, const Pen& pen, const Placement& at, Id parent) {
    Id id = new_stroke(w, at, parent);
    shape_from(w, id, brush, pen_stream(pen), samples);
    return w.alive(id) ? id : Id{};
}

bool cut(World& w, Id stroke, Vec2 from, Vec2 to, float radius) {
    const Stroke* s = w.get<Stroke>(stroke);
    std::vector<Sample> pts;
    packed::State stream;
    if (!s || !s->complete || saved_samples(w, *s, pts, stream) != Held::Yes) return false;
    bool touched;
    std::vector<std::vector<Sample>> runs = outside(pts, Capsule{from, to, radius}, touched);
    if (!touched) return true;
    Brush brush = s->brush;
    const Placement* p = w.get<Placement>(stroke);
    Placement at = p ? *p : Placement{};
    Id parent = w.parent(stroke);
    if (runs.empty()) {
        w.destroy(stroke);
        return true;
    }
    shape_from(w, stroke, brush, stream, runs.front());
    for (size_t k = 1; k < runs.size(); ++k) shape_from(w, new_stroke(w, at, parent), brush, stream, runs[k]);
    return true;
}

bool settle_sample(World& w, Id stroke, uint32_t index, float pressure, float altitude, float azimuth, float roll) {
    const Stroke* s = w.get<Stroke>(stroke);
    const Input* in = w.get<Input>(stroke);
    if (!s || !in || index < s->nsamples || index - s->nsamples >= pending(*in)) return false;
    uint32_t at = index - s->nsamples;
    Sample settled = in->pts[at];
    settled.pressure = pressure;
    settled.altitude = altitude;
    settled.azimuth = azimuth;
    settled.roll = roll;
    bool ok;
    settled = packed::kept(sample_schema(), in->packer, settled, ok);
    if (!ok) return false;
    Mut<Input> mi = w.write<Input>(stroke);
    mi->pts[at] = settled;
    mi->shaped = std::min(mi->shaped, index);
    return true;
}

Id begin(World& w, const Brush& brush, const Pen& pen, const Placement& at, Id parent) {
    Id id = new_stroke(w, at, parent);
    Stroke s;
    s.brush = brush;
    w.set(id, s);
    w.add<Unfinished>(id);
    w.set(id, Unsettled{});
    w.set(id, LiveSync{kLiveHz, 0});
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
    for (const Sample& p : pts) {
        bool ok;
        Sample k = packed::kept(sample_schema(), w.get<Input>(stroke)->packer, p, ok);
        if (!ok) {
            say(w, stroke, kSaidBadSample, "was given a sample that is not finite or is far off the board; such samples are dropped");
            continue;
        }
        {
            Mut<Input> in = w.write<Input>(stroke);
            in->pts[pending(*in)] = k;
            in->count = pending(*in) + 1;
        }
        if (w.get<Input>(stroke)->count == kPending && !seal_samples(w, stroke, false)) {
            w.report("ink: stroke %llx could not keep its samples; its saved samples are missing", (unsigned long long)stroke.v);
            return;
        }
    }
    const Input* in = w.get<Input>(stroke);
    const Stroke* s = w.get<Stroke>(stroke);
    // Shaping runs each step; samples left unshaped past a step or two mean the system is not running here.
    constexpr uint64_t kShapingSlack = 2;
    if (s->nsamples + pending(*in) > in->shaped && w.step_number() > in->shaped_step + kShapingSlack)
        say(w, stroke, kSaidUnshaped, "is not being shaped (its system is disabled or replaced, or another device has authority); its samples are kept");
}

void end(World& w, Id stroke) {
    if (w.has<Input>(stroke)) w.write<Input>(stroke)->ending = 1;
}

std::vector<Vec2> outline(World& w, Id stroke) {
    Points lanes;
    drawn(w, stroke, true, lanes);
    return polygon(lanes);
}

bool bounds(World& w, Id stroke, Bounds& out) {
    Points lanes;
    if (!drawn(w, stroke, false, lanes)) return false;
    out = Bounds{};
    for (const auto& lane : lanes)
        for (const Vec2& p : lane) {
            out.min = {std::min(out.min.x, p.x), std::min(out.min.y, p.y), 0};
            out.max = {std::max(out.max.x, p.x), std::max(out.max.y, p.y), 0};
        }
    return true;
}

std::vector<Sample> samples(World& w, Id stroke) {
    std::vector<Sample> out;
    const Stroke* s = w.get<Stroke>(stroke);
    if (!s) return out;
    float step;
    if (saved_samples(w, *s, out, step) == Held::Missing) return {};
    if (const Input* in = w.get<Input>(stroke)) out.insert(out.end(), in->pts, in->pts + pending(*in));
    return out;
}

} // namespace dv::ink
