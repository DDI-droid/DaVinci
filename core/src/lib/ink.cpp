#include "davinci/lib/ink.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <unordered_map>

#include "davinci/lib/freehand.hpp"
#include "davinci/payloads.hpp"

namespace dv::ink {

namespace {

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

// Derived from the stroke's components and rebuilt from them when missing: a cache, not state.
struct Shaping {
    explicit Shaping(const Brush& b) : live(options(b, false)) {}
    freehand::Live live;
    std::vector<Vec3> points;
    uint32_t chunked[2] = {0, 0};
    size_t boxed[2] = {0, 0};
    Box settled;
};

std::vector<Id> chunks_of(World& w, Id stroke) {
    std::vector<Id> out;
    w.children(stroke, [&](Id c) {
        if (w.has<Chunk>(c)) out.push_back(c);
    });
    return out;
}

// Appends samples [from, n) of a payload holding n samples that start at sample `at` of the stroke.
bool append_payload_samples(World& w, Id id, Hash128 h, size_t at, size_t n, size_t from, std::vector<Vec3>& out) {
    if (at + n <= from) return true;
    const auto* d = w.payloads().fetch(h, w.step_number());
    if (!d || d->size() != n * sizeof(Vec3)) {
        w.report("ink: saved samples of stroke %llx are missing", (unsigned long long)id.v);
        return false;
    }
    for (size_t k = from > at ? from - at : 0; k < n; ++k) {
        Vec3 v;
        std::memcpy(&v, d->data() + k * sizeof(Vec3), sizeof(v));
        out.push_back(v);
    }
    return true;
}

// Appends the stroke's pen samples from index `from` on: folded ones, sealed blocks, then the open block.
bool read_samples(World& w, Id id, size_t from, std::vector<Vec3>& out) {
    size_t at = 0;
    if (const PenBlocks* pb = w.get<PenBlocks>(id)) {
        PenBlocks blocks = *pb;
        if (blocks.earlier_count && !append_payload_samples(w, id, blocks.earlier, 0, size_t(blocks.earlier_count), from, out)) return false;
        at = size_t(blocks.earlier_count);
        for (uint32_t b = 0; b < blocks.count; ++b, at += kBlock)
            if (!append_payload_samples(w, id, blocks.blocks[b], at, kBlock, from, out)) return false;
    }
    if (const Input* in = w.get<Input>(id))
        for (size_t k = from > at ? from - at : 0; k < in->count; ++k) out.push_back(in->pts[k]);
    return true;
}

size_t recorded(World& w, Id id) {
    const PenBlocks* pb = w.get<PenBlocks>(id);
    const Input* in = w.get<Input>(id);
    return (pb ? size_t(pb->earlier_count) + size_t(pb->count) * kBlock : 0) + (in ? in->count : 0);
}

void shape(World& w, Id id, Shaping& sh) {
    sh.live.frame(sh.points);
    std::span<const Vec2> sides[2] = {sh.live.settled_left(), sh.live.settled_right()};
    std::span<const Vec2> live = sh.live.live();
    if (live.empty() || sides[0].size() < sh.chunked[0] * kChunk || sides[1].size() < sh.chunked[1] * kChunk) return;
    size_t rest[2];
    for (uint32_t side = 0; side < 2; ++side) {
        while (sides[side].size() >= (sh.chunked[side] + 1) * kChunk) {
            Chunk c;
            c.side = side;
            c.index = sh.chunked[side];
            c.count = kChunk;
            std::memcpy(c.pts, sides[side].data() + size_t(c.index) * kChunk, sizeof(c.pts));
            w.set(w.create(id), c);
            ++sh.chunked[side];
        }
        rest[side] = sides[side].size() - size_t(sh.chunked[side]) * kChunk;
        sh.settled.add(sides[side].subspan(sh.boxed[side]));
        sh.boxed[side] = sides[side].size();
    }
    size_t total = rest[0] + rest[1] + live.size();
    if (total > kTail) {
        w.report("ink: stroke %llx has %zu unsettled outline points, more than its tail holds; frame skipped", (unsigned long long)id.v, total);
        return;
    }
    Tail t;
    t.left = uint32_t(rest[0]);
    t.right = uint32_t(rest[1]);
    t.split = uint32_t(sh.live.split());
    t.count = uint32_t(total);
    Vec2* out = t.pts;
    for (uint32_t side = 0; side < 2; ++side) out = std::copy(sides[side].end() - long(rest[side]), sides[side].end(), out);
    std::copy(live.begin(), live.end(), out);
    w.set(id, t);
    Box b = sh.settled;
    b.add(live);
    set_bounds(w, id, b);
}

void store_outline(World& w, Id id, Stroke s, std::span<const Vec2> poly) {
    s.outline = w.payloads().put(poly.data(), poly.size() * sizeof(Vec2), w.step_number());
    s.noutline = uint32_t(poly.size());
    s.complete = 1;
    w.set(id, s);
    Box b;
    b.add(poly);
    set_bounds(w, id, b);
    for (Id c : chunks_of(w, id)) w.destroy(c);
    w.remove<Tail>(id);
    w.remove<LiveSync>(id);
    w.remove<Input>(id);
}

// The finished stroke keeps every pen sample, folded into one payload.
void finish(World& w, Id id, std::span<const Vec3> points, const Stroke& s) {
    std::vector<Vec2> poly = freehand::outline(points, options(s.brush, true));
    store_outline(w, id, s, poly);
    PenBlocks kept;
    kept.earlier = w.payloads().put(points.data(), points.size_bytes(), w.step_number());
    kept.earlier_count = points.size();
    w.set(id, kept);
}

// A full list of blocks folds into one payload of every sealed sample, so a stroke can be any length.
bool fold(World& w, Id id, PenBlocks& pb) {
    std::vector<Vec3> all;
    all.reserve(size_t(pb.earlier_count) + size_t(pb.count) * kBlock);
    if (pb.earlier_count && !append_payload_samples(w, id, pb.earlier, 0, size_t(pb.earlier_count), 0, all)) return false;
    for (uint32_t b = 0; b < pb.count; ++b)
        if (!append_payload_samples(w, id, pb.blocks[b], size_t(pb.earlier_count) + size_t(b) * kBlock, kBlock, 0, all)) return false;
    pb.earlier = w.payloads().put(all.data(), all.size() * sizeof(Vec3), w.step_number());
    pb.earlier_count = all.size();
    pb.count = 0;
    std::fill(std::begin(pb.blocks), std::end(pb.blocks), Hash128{});
    return true;
}

// Seals the open block of samples into a payload; the samples stay in the open block if they cannot be sealed.
bool seal(World& w, Id id) {
    PenBlocks pb = w.read<PenBlocks>(id).value_or(PenBlocks{});
    if (pb.count == kBlocks && !fold(w, id, pb)) return false;
    const Input* in = w.get<Input>(id);
    pb.blocks[pb.count++] = w.payloads().put(in->pts, sizeof(in->pts), w.step_number());
    w.set(id, pb);
    w.write<Input>(id)->count = 0;
    return true;
}

} // namespace

void register_types(World& w) {
    w.component<Stroke>(Storage::Table);
    w.component<Chunk>(Storage::Table);
    w.component<Tail>(Storage::Sparse, kTypeNoSave);
    w.component<Input>(Storage::Sparse, kTypeNoSync | kTypeNoSave | kTypeNoCopy);
    w.component<PenBlocks>(Storage::Sparse, kTypeNoCopy);
}

void install(World& w) {
    if (w.has_system("dv.ink.shape")) return;
    auto cache = std::make_shared<std::unordered_map<uint64_t, std::unique_ptr<Shaping>>>();
    w.system("dv.ink.shape", [cache](World& w) {
        std::vector<Id> ids;
        w.query<const Input>().each([&](Id id, const Input&) { ids.push_back(id); });
        for (Id id : ids) {
            const Stroke* s = w.get<Stroke>(id);
            if (!s || s->complete || authority_of(w, id).device != w.device()) continue;
            Stroke stroke = *s;
            bool ending = w.get<Input>(id)->ending != 0;
            std::unique_ptr<Shaping>& sh = (*cache)[id.v];
            if (!sh) {
                sh = std::make_unique<Shaping>(stroke.brush);
                for (Id c : chunks_of(w, id)) ++sh->chunked[w.get<Chunk>(c)->side & 1];
            }
            size_t before = sh->points.size();
            if (!read_samples(w, id, before, sh->points)) continue;
            if (ending) {
                finish(w, id, sh->points, stroke);
                cache->erase(id.v);
                continue;
            }
            if (sh->points.size() != before) shape(w, id, *sh);
            Mut<Input> in = w.write<Input>(id);
            in->shaped = uint32_t(sh->points.size());
            in->shaped_step = w.step_number();
        }
        for (auto it = cache->begin(); it != cache->end();)
            it = w.has<Input>(Id(it->first)) ? std::next(it) : cache->erase(it);
    });
}

void recover(World& w) {
    std::vector<Id> ids;
    w.query<const Stroke>().each([&](Id id, const Stroke& s) {
        if (!s.complete && !w.has<Input>(id) && authority_of(w, id).device == w.device()) ids.push_back(id);
    });
    for (Id id : ids) {
        Stroke s = *w.get<Stroke>(id);
        std::vector<Vec3> pts;
        if (read_samples(w, id, 0, pts) && !pts.empty()) {
            finish(w, id, pts, s);
            continue;
        }
        std::vector<std::pair<uint32_t, const Chunk*>> sides[2];
        for (Id c : chunks_of(w, id))
            if (const Chunk* ch = w.get<Chunk>(c)) sides[ch->side & 1].push_back({ch->index, ch});
        if (sides[0].empty() && sides[1].empty()) {
            w.destroy(id);
            continue;
        }
        std::vector<Vec2> poly;
        for (uint32_t side = 0; side < 2; ++side) std::sort(sides[side].begin(), sides[side].end(), [](auto& a, auto& b) { return a.first < b.first; });
        for (auto& [i, ch] : sides[0]) poly.insert(poly.end(), ch->pts, ch->pts + ch->count);
        for (auto it = sides[1].rbegin(); it != sides[1].rend(); ++it) poly.insert(poly.end(), std::make_reverse_iterator(it->second->pts + it->second->count), std::make_reverse_iterator(it->second->pts));
        store_outline(w, id, s, poly);
    }
}

Id create(World& w, std::span<const Vec3> pts, const Brush& brush, const Placement& at, Id parent) {
    Id id = w.create(parent);
    w.set(id, at);
    Stroke s;
    s.brush = brush;
    finish(w, id, pts, s);
    return id;
}

Id begin(World& w, const Brush& brush, const Placement& at, Id parent) {
    Id id = w.create(parent);
    w.set(id, at);
    Stroke s;
    s.brush = brush;
    w.set(id, s);
    w.set(id, Tail{});
    w.set(id, LiveSync{120, 0});
    Input in;
    in.shaped_step = w.step_number();
    w.set(id, in);
    return id;
}

void add(World& w, Id stroke, std::span<const Vec3> pts) {
    if (!w.has<Input>(stroke)) {
        if (!pts.empty()) w.report("ink: %zu samples for %llx, which is not being drawn here, were ignored", pts.size(), (unsigned long long)stroke.v);
        return;
    }
    while (!pts.empty()) {
        size_t n;
        {
            Mut<Input> in = w.write<Input>(stroke);
            n = std::min<size_t>(kBlock - in->count, pts.size());
            std::copy(pts.begin(), pts.begin() + long(n), in->pts + in->count);
            in->count += uint32_t(n);
        }
        pts = pts.subspan(n);
        if (w.get<Input>(stroke)->count == kBlock && !seal(w, stroke)) {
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

// A tail as another device sent it is used only if its counts fit what it holds.
bool valid_tail(const Tail& t) { return t.count <= kTail && t.left <= t.count && t.right <= t.count - t.left && t.split <= t.count - t.left - t.right; }

// Settled points along each side, from the chunks that arrived in order; a missing chunk ends that side.
void chunk_sides(World& w, Id stroke, std::vector<Vec2> (&sides)[2]) {
    std::vector<std::pair<uint32_t, Id>> chunks[2];
    w.children(stroke, [&](Id c) {
        if (const Chunk* ch = w.get<Chunk>(c)) chunks[ch->side & 1].push_back({ch->index, c});
    });
    for (uint32_t side = 0; side < 2; ++side) {
        std::sort(chunks[side].begin(), chunks[side].end());
        for (size_t i = 0; i < chunks[side].size() && chunks[side][i].first == i; ++i) {
            const Chunk* ch = w.get<Chunk>(chunks[side][i].second);
            sides[side].insert(sides[side].end(), ch->pts, ch->pts + std::min(ch->count, kChunk));
        }
    }
}

} // namespace

std::vector<Vec2> outline(World& w, Id stroke) {
    const Stroke* s = w.get<Stroke>(stroke);
    std::vector<Vec2> out;
    if (!s) return out;
    if (s->complete)
        if (const auto* d = w.payloads().fetch(s->outline, w.step_number())) {
            out.resize(d->size() / sizeof(Vec2));
            std::memcpy(out.data(), d->data(), out.size() * sizeof(Vec2));
            return out;
        }
    std::vector<Vec2> sides[2];
    chunk_sides(w, stroke, sides);
    const Tail* t = w.get<Tail>(stroke);
    if (t && !valid_tail(*t)) t = nullptr;
    uint32_t nlive = t ? t->count - t->left - t->right : 0;
    const Vec2* live = t ? t->pts + t->left + t->right : nullptr;
    if (t) {
        sides[0].insert(sides[0].end(), t->pts, t->pts + t->left);
        sides[1].insert(sides[1].end(), t->pts + t->left, t->pts + t->left + t->right);
    }
    out = sides[0];
    if (t) out.insert(out.end(), live, live + t->split);
    out.insert(out.end(), sides[1].rbegin(), sides[1].rend());
    if (t) out.insert(out.end(), live + t->split, live + nlive);
    return out;
}

} // namespace dv::ink
