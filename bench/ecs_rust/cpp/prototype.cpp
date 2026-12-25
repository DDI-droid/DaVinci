// The prototype store with bench/ecs/prototype/adapter.hpp as it is, plus the checks.
#include "prototype/adapter.hpp"

#include "checked.hpp"

struct Prototype : proto::ProtoStore {
    using proto::ProtoStore::ProtoStore;
    static constexpr bool kOwnQueries = false;

    Transform transform(uint32_t i) { return w.get<Transform>(i, cT); }
    Bounds bounds(uint32_t i) { return w.get<Bounds>(i, cB); }
    std::optional<Velocity> velocity(uint32_t i) {
        if (!w.tables[w.loc[i] >> proto::dv::kRowBits].has(cV)) return std::nullopt;
        return w.get<Velocity>(i, cV);
    }
    bool highlighted(uint32_t i) { return w.pool(cHL).has(i); }
    std::optional<Spin> spin(uint32_t i, bool runtime) {
        const Spin* v = w.pool(runtime ? cRSpin : cSpin).get<Spin>(i);
        return v ? std::optional(*v) : std::nullopt;
    }
    template <class F> void eachChild(uint32_t g, F&& f) {
        for (uint32_t c : w.children[g]) f(c);
    }
};

int main(int argc, char** argv) { return runBench<Checked<Prototype>>(argc, argv); }
