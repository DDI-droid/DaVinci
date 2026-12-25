// DaVinci's store with bench/ecs/store_adapter.hpp as it is, plus the checks.
#ifdef OLD_CALLS
#include "old_calls.hpp"
using Calls = OldCalls;
#else
#include "store_adapter.hpp"
using Calls = V1Store;
#endif

#include "checked.hpp"

struct ById : Calls {
    using Calls::Calls;
    static constexpr bool kOwnQueries = true;

    Transform transform(uint32_t i) { return *at<Transform>(id(i), cT); }
    Bounds bounds(uint32_t i) { return *at<Bounds>(id(i), cB); }
    std::optional<Velocity> velocity(uint32_t i) {
        const Velocity* v = at<Velocity>(id(i), cV);
        return v ? std::optional(*v) : std::nullopt;
    }
    bool highlighted(uint32_t i) { return at<Highlight>(id(i), cHL) != nullptr; }
    std::optional<Spin> spin(uint32_t i, bool runtime) {
        const Spin* v = at<Spin>(id(i), runtime ? cRSpin : cSpin);
        return v ? std::optional(*v) : std::nullopt;
    }
    template <class F> void eachChild(uint32_t g, F&& f) {
        for (Id c : s->kids(id(g))) f(idx(c));
    }
};

int main(int argc, char** argv) { return runBench<Checked<ById>>(argc, argv); }
