#pragma once
#include <memory>

#include "bodies.hpp"
#include "calls.hpp"
#include "fall.hpp"

// The boards that the tests and the measurements run their code on.
namespace worlds {

inline std::unique_ptr<dv::World> with_root(dv::Id& root) {
    auto w = dv::World::create(1, size_t(1) << 32);
    dv::register_framework(*w);
    root = w->create();
    w->add<dv::Root>(root);
    w->set(root, dv::Placement{});
    return w;
}

inline std::unique_ptr<dv::World> with_root() {
    dv::Id root;
    return with_root(root);
}

inline std::unique_ptr<dv::World> with_falling(int n) {
    dv::Id root;
    auto w = with_root(root);
    for (int i = 0; i < n; ++i) {
        const dv::Id e = w->create(root);
        dv::Placement p;
        p.pos = {i * 10.0, 100.0 + i % 97, 0};
        w->set(e, p);
        w->set(e, falling::Falls{0, 0.5f + float(i % 5) * 0.1f});
    }
    return w;
}

inline std::unique_ptr<dv::World> with_bodies(int n) {
    dv::Id root;
    auto w = with_root(root);
    for (int i = 0; i < n; ++i) {
        const float row = float(i / 100), column = float(i % 100);
        w->set(w->create(root), bodies::Body{column * 10 + row, 20 + row * 3, float(i % 7) - 3, 0, 1 + float(i % 3) * 0.5f});
    }
    return w;
}

// Entities in several tables, some with sparse components, all children of one group.
inline std::unique_ptr<dv::World> with_fighters(int n) {
    dv::Id root;
    auto w = with_root(root);
    w->set(root, fight::Seen{});
    const dv::Id group = w->create(root);
    for (int i = 0; i < n; ++i) {
        const dv::Id e = w->create(group);
        w->set(e, fight::Health{double(i % 13), i % 4});
        if (i % 2) {
            dv::Placement p;
            p.pos.x = i;
            w->set(e, p);
        }
        if (i % 3 == 0) w->set(e, fight::Shield{float(i % 5)});
        if (i % 5 == 0) w->add<fight::Marked>(e);
        if (i % 7 == 0) w->add<fight::Frozen>(e);
    }
    return w;
}

} // namespace worlds
