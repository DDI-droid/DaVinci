// Hand-written arrays indexed by the element's number, with the adapter of the 7 December comparison, plus the checks.
#include "others/arrays_adapter.hpp"

#include "checked.hpp"

struct Arrays : Store {
    using Store::Store;
    static constexpr bool kOwnQueries = false;

    Transform transform(uint32_t i) { return tr[i]; }
    Bounds bounds(uint32_t i) { return bd[i]; }
    std::optional<Velocity> velocity(uint32_t i) { return at(vel, i); }
    bool highlighted(uint32_t i) { return hl.slot[i] >= 0; }
    std::optional<Spin> spin(uint32_t i, bool runtime) {
        if (!runtime) return at(Store::spin, i);
        if (rtPlace.empty()) {
            rtPlace.assign(tr.size(), -1);
            for (size_t j = 0; j < rt.owner.size(); ++j) rtPlace[rt.owner[j]] = int32_t(j);
        }
        if (rtPlace[i] < 0) return std::nullopt;
        Spin v;
        std::memcpy(&v, rt.data.data() + size_t(rtPlace[i]) * rt.size, sizeof v);
        return v;
    }
    template <class F> void eachChild(uint32_t g, F&& f) {
        for (uint32_t c : children[g]) f(c);
    }

private:
    std::vector<int32_t> rtPlace;
    template <class T> static std::optional<T> at(const Side<T>& side, uint32_t i) {
        return side.slot[i] >= 0 ? std::optional(side.data[size_t(side.slot[i])]) : std::nullopt;
    }
};

int main(int argc, char** argv) { return runBench<Checked<Arrays>>(argc, argv); }
