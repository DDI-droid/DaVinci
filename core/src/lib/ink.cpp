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

// Appends the stroke's pen samples from index `from` on: sealed blocks first, then the open one.
bool read_samples(World& w, Id id, size_t from, std::vector<Vec3>& out) {
    size_t at = 0;
    if (const PenBlocks* pb = w.get<PenBlocks>(id)) {
        PenBlocks blocks = *pb;
        for (uint32_t b = 0; b < blocks.count; ++b, at += kBlock) {
            if (at + kBlock <= from) continue;
            const auto* d = w.payloads().fetch(blocks.blocks[b], w.step_number());
            if (!d || d->size() != kBlock * sizeof(Vec3)) {
                w.report("ink: sample block %u of stroke %llx is missing", b, (unsigned long long)id.v);
                return false;
            }
            for (size_t k = from > at ? from - at : 0; k < kBlock; ++k) {
                Vec3 v;
                std::memcpy(&v, d->data() + k * sizeof(Vec3), sizeof(v));
                out.push_back(v);
            }
        }
    }
    if (const Input* in = w.get<Input>(id))
        for (size_t k = from > at ? from - at : 0; k < in->count; ++k) out.push_back(in->pts[k]);
    return true;
}

size_t recorded(World& w, Id id) {
    const PenBlocks* pb = w.get<PenBlocks>(id);
    const Input* in = w.get<Input>(id);
    return (pb ? size_t(pb->count) * kBlock : 0) + (in ? in->count : 0);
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
    w.remove<PenBlocks>(id);
}

void finish(World& w, Id id, std::span<const Vec3> points, const Stroke& s) {
    std::vector<Vec2> poly = freehand::outline(points, options(s.brush, true));
    store_outline(w, id, s, poly);
}

// Seals the open block of samples into a payload; false when the stroke has no room for another block.
bool seal(World& w, Id id) {
    PenBlocks pb = w.read<PenBlocks>(id).value_or(PenBlocks{});
    if (pb.count == kBlocks) return false;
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
    w.component<PenBlocks>(Storage::Sparse, kTypeNoSync | kTypeNoCopy);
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
            w.report("ink: stroke %llx reached its %u-sample limit; it ends here and %zu samples were not kept", (unsigned long long)stroke.v, kBlock * kBlocks, pts.size());
            w.write<Input>(stroke)->ending = 1;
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

std::vector<Vec2> outline(World& w, Id stroke) {
    const Stroke* s = w.get<Stroke>(stroke);
    std::vector<Vec2> out;
    if (!s) return out;
    if (s->complete) {
        if (const auto* d = w.payloads().fetch(s->outline, w.step_number())) {
            out.resize(d->size() / sizeof(Vec2));
            std::memcpy(out.data(), d->data(), out.size() * sizeof(Vec2));
            return out;
        }
    }
    const Tail* t = w.get<Tail>(stroke);
    if (!t) return out;
    std::vector<std::pair<uint32_t, Id>> chunks[2];
    w.children(stroke, [&](Id c) {
        if (const Chunk* ch = w.get<Chunk>(c)) chunks[ch->side & 1].push_back({ch->index, c});
    });
    std::vector<Vec2> sides[2];
    for (uint32_t side = 0; side < 2; ++side) {
        std::sort(chunks[side].begin(), chunks[side].end());
        for (size_t i = 0; i < chunks[side].size(); ++i) {
            if (chunks[side][i].first != i) return {};
            const Chunk* ch = w.get<Chunk>(chunks[side][i].second);
            sides[side].insert(sides[side].end(), ch->pts, ch->pts + ch->count);
        }
    }
    sides[0].insert(sides[0].end(), t->pts, t->pts + t->left);
    sides[1].insert(sides[1].end(), t->pts + t->left, t->pts + t->left + t->right);
    const Vec2* live = t->pts + t->left + t->right;
    uint32_t nlive = t->count - t->left - t->right;
    out = sides[0];
    out.insert(out.end(), live, live + std::min(t->split, nlive));
    out.insert(out.end(), sides[1].rbegin(), sides[1].rend());
    out.insert(out.end(), live + std::min(t->split, nlive), live + nlive);
    return out;
}

} // namespace dv::ink
