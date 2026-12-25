// flecs with the adapter of the 7 December comparison, plus the checks.
#include "others/flecs_adapter.hpp"

#include "checked.hpp"

struct Flecs : Store {
    using Store::Store;
    static constexpr bool kOwnQueries = false;

    Transform transform(uint32_t i) { return elems[i].get<Transform>(); }
    Bounds bounds(uint32_t i) { return elems[i].get<Bounds>(); }
    std::optional<Velocity> velocity(uint32_t i) { return copied(elems[i].try_get<Velocity>()); }
    bool highlighted(uint32_t i) { return elems[i].has<Highlight>(); }
    std::optional<Spin> spin(uint32_t i, bool runtime) {
        if (!runtime) return copied(elems[i].try_get<Spin>());
        return copied(static_cast<const Spin*>(ecs_get_id(world, elems[i], rspin)));
    }
    template <class F> void eachChild(uint32_t g, F&& f) {
        qChildren.set_var("parent", groups[g]).run([&](flecs::iter& it) {
            while (it.next())
                for (auto i : it) f(dense(it.entity(i).id()));
        });
    }

private:
    template <class T> static std::optional<T> copied(const T* v) { return v ? std::optional(*v) : std::nullopt; }
};

int main(int argc, char** argv) { return runBench<Checked<Flecs>>(argc, argv); }
