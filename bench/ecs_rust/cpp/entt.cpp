// EnTT with the adapter of the 7 December comparison, plus the checks.
#include "others/entt_adapter.hpp"

#include "checked.hpp"

struct EnTT : Store {
    using Store::Store;
    static constexpr bool kOwnQueries = false;

    Transform transform(uint32_t i) { return reg.get<Transform>(elems[i]); }
    Bounds bounds(uint32_t i) { return reg.get<Bounds>(elems[i]); }
    std::optional<Velocity> velocity(uint32_t i) { return copied(reg.try_get<Velocity>(elems[i])); }
    bool highlighted(uint32_t i) { return reg.all_of<Highlight>(elems[i]); }
    std::optional<Spin> spin(uint32_t i, bool runtime) {
        if (!runtime) return copied(reg.try_get<Spin>(elems[i]));
        if (!rspin->contains(elems[i])) return std::nullopt;
        Spin v;
        std::memcpy(&v, rspin->get(elems[i]).b, sizeof v);
        return v;
    }
    template <class F> void eachChild(uint32_t g, F&& f) {
        for (Ent c : reg.get<Children>(groups[g]).list) f(denseOf[idx(c)]);
    }

private:
    template <class T> static std::optional<T> copied(const T* v) { return v ? std::optional(*v) : std::nullopt; }
};

int main(int argc, char** argv) { return runBench<Checked<EnTT>>(argc, argv); }
