// Both stores in one process: every workload runs on both within the same frame, in alternating order, so they share
// memory and CPU conditions. On a noisy machine this is the comparison to trust. Prints each store's p50 and the median
// of the per-frame ratios (v1 / prototype).
#include <map>

#include "prototype/adapter.hpp"
#include "store_adapter.hpp"

namespace {

struct Pair {
    std::vector<double> proto, v1, ratio;
};

double median(std::vector<double> v) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

} // namespace

int main(int argc, char** argv) {
    Config cfg = parseArgs(argc, argv);
    Board board = makeBoard(cfg.n, cfg.groups, false);
    proto::ProtoStore P(cfg);
    V1Store V(cfg);
    P.build(board);
    V.build(board);
    Grid gridP, gridV;
    gridP.init(board.tr);
    gridV.init(board.tr);

    Sampler sampler(cfg.n, 7);
    Rng rng(99);
    const uint32_t k = cfg.batch;
    std::vector<uint32_t> pick(k), groupPick(k), readIds(100000), viewIds, evTargets(k);
    std::vector<float> evImpulse(k);
    Bytes bytesP, bytesV;
    bytesP.reserve(size_t(k) * 32);
    bytesV.reserve(size_t(k) * 32);
    auto take = [&] {
        const uint32_t* p = sampler.take(k);
        std::copy(p, p + k, pick.begin());
    };
    std::map<std::string, Pair> rows;
    std::vector<std::string> order;

    {
        std::vector<uint32_t> r(100000);
        Rng dr(5);
        for (auto& v : r) v = dr.below(cfg.n);
        auto best = [](auto&& fn) {
            double b = 1e30;
            for (int i = 0; i < 15; ++i) {
                Timer t;
                fn();
                b = std::min(b, t.us());
            }
            return b;
        };
        double pLoc = best([&] {
            uint64_t s = 0;
            for (uint32_t e : r) s += P.w.loc[e];
            g_sink = float(s);
        });
        double vLoc = best([&] {
            uint64_t s = 0;
            for (uint32_t e : r) s += V.s->loc(V1Store::id(e))->row;
            g_sink = float(s);
        });
        double pGet = best([&] { g_sink = P.randomRead(r.data(), uint32_t(r.size())); });
        double vGet = best([&] { g_sink = V.randomRead(r.data(), uint32_t(r.size())); });
        std::vector<const Transform*> ptrs(r.size());
        for (size_t i = 0; i < r.size(); ++i) ptrs[i] = static_cast<const Transform*>(V.s->get(V1Store::id(r[i]), V.cT));
        double vData = best([&] {
            float s = 0;
            for (auto* p : ptrs) s += p->x;
            g_sink = s;
        });
        std::vector<const Transform*> pptrs(r.size());
        for (size_t i = 0; i < r.size(); ++i) pptrs[i] = &P.w.get<Transform>(r[i], P.cT);
        double pData = best([&] {
            float s = 0;
            for (auto* p : pptrs) s += p->x;
            g_sink = s;
        });
        std::printf("100k random, best of 15 (us): loc proto %.0f v1 %.0f | data only proto %.0f v1 %.0f | full get proto %.0f v1 %.0f\n", pLoc, vLoc,
                    pData, vData, pGet, vGet);
    }

    for (uint32_t f = 0; f < cfg.warmup + cfg.frames; ++f) {
        bool rec = f >= cfg.warmup, v1First = f & 1;
        auto both = [&](const std::string& key, auto&& fp, auto&& fv) {
            double tp, tv;
            if (v1First) {
                Timer a;
                fv();
                tv = a.us();
                Timer b;
                fp();
                tp = b.us();
            } else {
                Timer b;
                fp();
                tp = b.us();
                Timer a;
                fv();
                tv = a.us();
            }
            if (!rec) return;
            if (!rows.count(key)) order.push_back(key);
            Pair& r = rows[key];
            r.proto.push_back(tp);
            r.v1.push_back(tv);
            r.ratio.push_back(tv / std::max(tp, 1e-3));
        };
        both("a_velocity_10k_of_1M", [&] { P.sysVelocity(); }, [&] { V.sysVelocity(); });
        both("b_full_pass_1M", [&] { P.passAll(); }, [&] { V.passAll(); });
        both("c_query_T_V_M", [&] { P.query3(); }, [&] { V.query3(); });
        take();
        both("d_attach_detach_10k", [&] { P.attachDetach(pick.data(), k); }, [&] { V.attachDetach(pick.data(), k); });
        Rng rp = rng, rv = rng;
        both("e_create_destroy_10k", [&] { P.createDestroy(k, rp); }, [&] { V.createDestroy(k, rv); });
        rng = rp;
        uint32_t ps[100];
        for (auto& p : ps) p = rng.below(cfg.groups);
        both("f_children_100_parents", [&] {
            float s = 0;
            for (uint32_t p : ps) s += P.childrenSum(p);
            g_sink = s;
        }, [&] {
            float s = 0;
            for (uint32_t p : ps) s += V.childrenSum(p);
            g_sink = s;
        });
        take();
        for (auto& g : groupPick) g = rng.below(cfg.groups);
        both("f_reparent_10k", [&] { P.reparent(pick.data(), groupPick.data(), k); }, [&] { V.reparent(pick.data(), groupPick.data(), k); });
        for (auto& id : readIds) id = rng.below(cfg.n);
        both("g_random_read_100k", [&] { g_sink = P.randomRead(readIds.data(), uint32_t(readIds.size())); },
             [&] { g_sink = V.randomRead(readIds.data(), uint32_t(readIds.size())); });
        take();
        both("h_move_feed_10k", [&] { P.moveFeed(pick.data(), k, gridP); }, [&] { V.moveFeed(pick.data(), k, gridV); });
        float x = rng.unit() * (kWorld - 100), y = rng.unit() * (kWorld - 100);
        gridP.query(x, y, x + 100, y + 100, viewIds);
        both("h_viewport_read", [&] { g_sink = P.randomRead(viewIds.data(), uint32_t(viewIds.size())); },
             [&] { g_sink = V.randomRead(viewIds.data(), uint32_t(viewIds.size())); });
        take();
        both("i_delta_10k_to_bytes", [&] {
            P.trackedWrite(pick.data(), k);
            bytesP.clear();
            P.collectDelta(bytesP);
        }, [&] {
            V.trackedWrite(pick.data(), k);
            bytesV.clear();
            V.collectDelta(bytesV);
        });
        for (uint32_t i = 0; i < k; ++i) {
            evTargets[i] = board.dynamicIds[rng.below(uint32_t(board.dynamicIds.size()))];
            evImpulse[i] = rng.unit();
        }
        both("k_events_10k", [&] { P.emitEvents(evTargets.data(), evImpulse.data(), k); },
             [&] { V.emitEvents(evTargets.data(), evImpulse.data(), k); });
    }
    std::printf("%-26s %12s %12s %10s\n", "workload (p50 us)", "prototype", "v1 store", "v1/proto");
    for (const std::string& key : order) {
        Pair& r = rows[key];
        std::printf("%-26s %12.2f %12.2f %9.2fx\n", key.c_str(), median(r.proto), median(r.v1), median(r.ratio));
    }
    std::printf("delta bytes: prototype %zu, v1 %zu\n", bytesP.size, bytesV.size);
    return 0;
}
