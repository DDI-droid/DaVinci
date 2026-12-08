// The store's own id index under the ink churn of id_index.cpp, so the integrated numbers line up with the model's.
//   bench_store_ids [--n 1000000] [--frames 30] [--sustain 36000000]
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

#include "davinci/arena.hpp"
#include "davinci/store.hpp"
#include "davinci/world.hpp"

using namespace dv;

namespace {

constexpr uint32_t kDevices = 4, kInkIds = 9, kStepIds = 10000, kChunkLife = 60, kTree = 100000, kView = 3000;

volatile uint64_t g_sink;

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed) {}
    uint64_t next() {
        s ^= s >> 12;
        s ^= s << 25;
        s ^= s >> 27;
        return s * 2685821657736338717ull;
    }
    uint32_t below(uint32_t n) { return uint32_t(((next() >> 32) * uint64_t(n)) >> 32); }
};

struct Timer {
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    double us() const { return std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count(); }
};

struct Xf {
    float x, y, c, s;
};
Xf compose(const Xf& p, const Xf& l) { return {p.x + p.c * l.x - p.s * l.y, p.y + p.s * l.x + p.c * l.y, p.c * l.c - p.s * l.s, p.s * l.c + p.c * l.s}; }

double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}
double pct(std::vector<double> v, double p) {
    std::sort(v.begin(), v.end());
    return v.empty() ? 0 : v[std::min(v.size() - 1, size_t(p * double(v.size())))];
}

struct Bench {
    Arena* arena = Arena::create_private(World::kDefaultReserve);
    Store* s = Store::create(arena, 0);
    TypeId pos, world, chunk, sel;
    uint32_t strokes, chunks;
    uint64_t next[kDevices] = {1, 1, 1, 1};
    std::vector<Id> surv;
    std::vector<Handle> handles;
    std::vector<Id> last;
    std::vector<uint32_t> roots, cold, warm, pick, dirty, views;

    explicit Bench(uint32_t n) {
        auto table_type = [&](const char* name, uint32_t size, Storage st) {
            TypeDesc d;
            d.name = name;
            d.size = size;
            d.align = 4;
            d.storage = st;
            d.fields.push_back({"bytes", 0, size, 1, Scalar::Bytes});
            return s->register_type(d);
        };
        pos = table_type("bench.Pos", sizeof(Xf), Storage::Table);
        world = table_type("bench.World", sizeof(Xf), Storage::Table);
        chunk = table_type("bench.Chunk", 8, Storage::Table);
        sel = table_type("bench.Selected", 4, Storage::Sparse);
        TypeId a[2] = {std::min(pos, world), std::max(pos, world)};
        strokes = s->table_for(a, 2);
        chunks = s->table_for(&chunk, 1);
        surv.reserve(n);
        Rng r(42);
        for (uint32_t i = 0; i < 100000; ++i) cold.push_back(r.below(n));
        std::vector<uint32_t> hot(2000);
        for (uint32_t& h : hot) h = r.below(n);
        for (uint32_t i = 0; i < 100000; ++i) warm.push_back(hot[i % hot.size()]);
        for (uint32_t i = 0; i < 10000; ++i) pick.push_back(r.below(n));
        std::sort(pick.begin(), pick.end());
        pick.erase(std::unique(pick.begin(), pick.end()), pick.end());
        for (uint32_t i = 0; i < 10000; ++i) dirty.push_back(r.below(n));
        for (uint32_t i = 0; i < 64; ++i) views.push_back(r.below(n - kView));
    }
    ~Bench() { Arena::destroy(arena); }

    Id make(uint32_t d) { return Id(uint16_t(d), next[d]++); }
    void quiet() { s->drain_log([](const StructOp&) {}); }

    // Fills the board as ink does: each stroke brings 8 chunks that are deleted 60 steps later.
    std::vector<double> build(uint32_t n, bool ink) {
        std::vector<double> steps;
        std::vector<std::vector<Id>> pending(kChunkLife + 1);
        size_t waiting = 0;
        Rng r(7);
        for (uint32_t step = 0; surv.size() < n || waiting; ++step) {
            auto& mine = pending[step % (kChunkLife + 1)];
            Timer t;
            for (uint32_t j = 0; j < (ink ? kStepIds / kInkIds : kStepIds) && surv.size() < n; ++j) {
                uint32_t d = uint32_t(surv.size() / 50) % kDevices;
                Id id = make(d);
                s->create_in_with_id(id, strokes);
                surv.push_back(id);
                for (uint32_t k = 1; ink && k < kInkIds; ++k) {
                    Id c = make(d);
                    s->create_in_with_id(c, chunks);
                    mine.push_back(c);
                    ++waiting;
                }
            }
            if (step >= kChunkLife) {
                auto& due = pending[(step - kChunkLife) % (kChunkLife + 1)];
                for (Id c : due) s->destroy(c);
                waiting -= due.size();
                due.clear();
            }
            steps.push_back(t.us());
            quiet();
        }
        for (uint32_t i = 0; i < surv.size(); ++i) {
            float a = float(r.below(6283)) / 1000.f;
            Xf v{float(r.below(1000)), float(r.below(1000)), std::cos(a), std::sin(a)};
            std::memcpy(s->get(surv[i], pos), &v, sizeof(v));
        }
        for (Id id : surv) handles.push_back(s->handle(id));
        // A forest of 1000 trees of 100, ten levels deep, members anywhere on the board.
        std::vector<uint8_t> used(surv.size(), 0);
        std::vector<uint32_t> members;
        while (members.size() < std::min<size_t>(kTree, surv.size() / 2)) {
            uint32_t m = r.below(uint32_t(surv.size()));
            if (!used[m]) used[m] = 1, members.push_back(m);
        }
        const uint32_t level_size[10] = {1, 2, 4, 8, 16, 16, 16, 16, 10, 11};
        for (uint32_t at = 0; at + 100 <= members.size();) {
            std::vector<uint32_t> prev;
            for (uint32_t lv = 0; lv < 10; ++lv) {
                std::vector<uint32_t> cur(members.begin() + at, members.begin() + at + level_size[lv]);
                at += level_size[lv];
                if (lv == 0) roots.push_back(cur[0]);
                else
                    for (uint32_t c : cur) s->set_parent(surv[c], surv[prev[r.below(uint32_t(prev.size()))]]);
                prev = cur;
            }
        }
        quiet();
        s->drain_changes([](Id, TypeId, const void*) {});
        return steps;
    }

    void churn_step() {
        std::vector<Id> made;
        made.reserve(kStepIds);
        for (uint32_t j = 0; j < kStepIds; ++j) {
            Id id = make((j / (50 * kInkIds)) % kDevices);
            s->create_in_with_id(id, chunks);
            made.push_back(id);
        }
        for (Id id : last) s->destroy(id);
        last.swap(made);
    }

    template <class Key> uint64_t walk(const std::vector<Key>& tops) {
        struct Fr {
            Key k;
            Xf w;
        };
        std::vector<Fr> stack;
        uint64_t visited = 0;
        for (const Key& root : tops) {
            Xf w = *static_cast<const Xf*>(s->get(root, pos));
            *static_cast<Xf*>(s->get(root, world)) = w;
            stack.push_back({root, w});
            while (!stack.empty()) {
                Fr f = stack.back();
                stack.pop_back();
                ++visited;
                for (Handle c : s->kids(f.k)) {
                    Key k;
                    if constexpr (std::is_same_v<Key, Handle>) k = c;
                    else k = c.id;
                    Xf kw = compose(f.w, *static_cast<const Xf*>(s->get(k, pos)));
                    *static_cast<Xf*>(s->get(k, world)) = kw;
                    stack.push_back({k, kw});
                }
            }
        }
        return visited;
    }

    size_t index_bytes() const {
        size_t b = s->index.bytes();
        for (RecPage* p : s->pages.at) b += p ? sizeof(RecPage) : 0;
        for (const Vec<uint64_t>& l : s->free_slots.level) b += l.cap * sizeof(uint64_t);
        for (size_t i = 0; i < s->pools.n; ++i)
            for (MemberPage* m : s->pools[i].member.at) b += m ? sizeof(MemberPage) : 0;
        return b;
    }
};

enum Work { kCold, kWarm, kHint, kViewport, kTreeHandles, kTreeIds, kAttach, kCollect, kChurn, kWorkCount };
const char* kName[kWorkCount] = {"read 100k by id, cold", "read 100k by id, warm", "read 100k by handle", "viewport 64 x 3000",
                                 "transforms by handle", "transforms by id", "attach+detach 10k sparse", "collect 10k changes",
                                 "create+delete 10k"};

double run(Bench& b, Work w) {
    Store& s = *b.s;
    if (w == kCollect)
        for (uint32_t i : b.dirty) s.mark(b.surv[i], b.pos);
    std::vector<Handle> tops;
    std::vector<Id> top_ids;
    if (w == kTreeHandles)
        for (uint32_t r : b.roots) tops.push_back(b.handles[r]);
    if (w == kTreeIds)
        for (uint32_t r : b.roots) top_ids.push_back(b.surv[r]);
    std::vector<std::byte> out;
    out.reserve(b.dirty.size() * 24);
    Timer t;
    switch (w) {
    case kCold:
    case kWarm: {
        float sum = 0;
        for (uint32_t i : w == kCold ? b.cold : b.warm) sum += static_cast<const Xf*>(s.get(b.surv[i], b.pos))->x;
        g_sink = uint64_t(sum);
        break;
    }
    case kHint: {
        float sum = 0;
        for (uint32_t i : b.cold) sum += static_cast<const Xf*>(s.get(b.handles[i], b.pos))->x;
        g_sink = uint64_t(sum);
        break;
    }
    case kViewport: {
        float sum = 0;
        for (uint32_t v : b.views)
            for (uint32_t i = v; i < v + kView; ++i) sum += static_cast<const Xf*>(s.get(b.surv[i], b.pos))->x;
        g_sink = uint64_t(sum);
        break;
    }
    case kTreeHandles: g_sink = b.walk(tops); break;
    case kTreeIds: g_sink = b.walk(top_ids); break;
    case kAttach: {
        uint32_t v = 1;
        for (uint32_t i : b.pick) s.add(b.surv[i], b.sel, &v);
        for (size_t k = b.pick.size(); k-- > 0;) s.remove(b.surv[b.pick[k]], b.sel);
        break;
    }
    case kCollect:
        s.drain_changes([&](Id id, TypeId, const void* v) {
            size_t at = out.size();
            out.resize(at + 8 + sizeof(Xf));
            std::memcpy(out.data() + at, &id, 8);
            std::memcpy(out.data() + at + 8, v, sizeof(Xf));
        });
        break;
    case kChurn: b.churn_step(); break;
    default: break;
    }
    double us = t.us();
    b.quiet();
    return us;
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    uint32_t n = 1000000, frames = 30;
    uint64_t sustain = 36000000;
    for (int i = 1; i + 1 < argc; i += 2) {
        std::string a = argv[i];
        uint64_t v = std::strtoull(argv[i + 1], nullptr, 10);
        if (a == "--n") n = uint32_t(v);
        else if (a == "--frames") frames = uint32_t(v);
        else if (a == "--sustain") sustain = v;
    }
    for (bool ink : {true, false}) {
        Bench b(n);
        std::vector<double> steps = b.build(n, ink);
        std::printf("\n== the store, %s: %u live elements ==\n", ink ? "ink churn" : "no churn", n);
        std::printf("growth from empty (ms): worst step %.2f, p99 %.2f, median %.3f\n", *std::max_element(steps.begin(), steps.end()) / 1000,
                    pct(steps, 0.99) / 1000, median(steps) / 1000);
        std::vector<std::vector<double>> t(kWorkCount);
        for (uint32_t f = 0; f < frames + 2; ++f)
            for (int w = 0; w < kWorkCount; ++w) {
                double us = run(b, Work(w));
                if (f >= 2) t[size_t(w)].push_back(us);
            }
        const double ops[kWorkCount] = {100000, 100000, 100000, 64.0 * kView, double(b.roots.size() * 100), double(b.roots.size() * 100),
                                        2.0 * double(b.pick.size()), double(b.dirty.size()), 2.0 * kStepIds};
        std::printf("%-28s %10s\n", "p50 ns per op", "store");
        for (int w = 0; w < kWorkCount; ++w) std::printf("%-28s %10.1f\n", kName[w], median(t[size_t(w)]) * 1000 / ops[w]);
        double live = double(b.s->index.live);
        std::printf("index bytes per live element: %.1f", double(b.index_bytes()) / live);
        Timer st;
        uint64_t done = 0;
        for (; done < sustain && st.us() < 120e6; done += kStepIds) {
            b.churn_step();
            b.quiet();
        }
        std::printf(", after %llu more ids created and deleted: %.1f (slots in use %u, id table %.1f MB)\n", (unsigned long long)done,
                    double(b.index_bytes()) / double(b.s->index.live), b.s->next_slot, double(b.s->index.bytes()) / 1e6);
    }
    return 0;
}
