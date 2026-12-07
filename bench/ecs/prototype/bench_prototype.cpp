// Prototype DaVinci store on the shared harness. Hot components in archetype tables, toggled and agent components in
// sparse pools. Extra mode "treeinc" measures propagation down changed subtrees only.

#include "adapter.hpp"

#include <array>

using proto::Entity;
using proto::kTreeBit;
using proto::ProtoStore;

// Changes 1% of local transforms per frame and times propagation down the changed subtrees only.
int runTreeInc(const Config& cfg) {
    Stats st;
    ProtoStore s(cfg);
    st.who = s.name();
    Tree tree = makeTree(cfg.n, cfg.depth);
    s.buildTree(tree);
    s.propagate();
    std::vector<Transform> local = tree.local;
    Sampler sampler(tree.n, 23);
    Rng rng(29);
    uint32_t k = std::max(1u, tree.n / 100);
    std::string key = "f_propagate_changed_1pct_depth_" + std::to_string(cfg.depth);
    for (uint32_t f = 0; f < cfg.warmup + cfg.frames; ++f) {
        const uint32_t* ids = sampler.take(k);
        for (uint32_t i = 0; i < k; ++i) {
            Entity e = ids[i];
            LocalT& l = s.w.get<LocalT>(e, s.cL);
            l.t.x += 0.01f * rng.unit();
            local[e] = l.t;
            s.w.markChanged(e, kTreeBit);
        }
        Timer t; s.propagateChanged();
        if (f >= cfg.warmup) st.add(key, t.us());
    }
    std::vector<Transform> ref(tree.n);
    for (uint32_t i = 0; i < tree.n; ++i) {
        if (tree.parent[i] < 0) ref[i] = local[i];
        else compose(ref[size_t(tree.parent[i])], local[i], ref[i]);
    }
    uint32_t bad = 0;
    Rng r(5);
    for (int i = 0; i < 1000; ++i) {
        uint32_t id = r.below(tree.n);
        if (std::fabs(s.worldX(id) - ref[id].x) > 1e-2f * (1 + std::fabs(ref[id].x))) ++bad;
    }
    st.scalar("f_inc_mismatches_of_1000", bad);
    st.print();
    return 0;
}

int main(int argc, char** argv) {
    Config cfg = parseArgs(argc, argv);
    if (cfg.mode == "treeinc") return runTreeInc(cfg);
    return runBench<ProtoStore>(argc, argv);
}
