#include <string>
#include <vector>

#include "agent/api.hpp"
#include "davinci/bulk.hpp"

// 10,000 bodies that rest side by side, and one that has fallen for a long time.
dv::code_process::system("far body", [](dv::World&) {
    using dv::bulk::F32;
    std::vector<float> x, y, right, top;
    const auto add = [&](float at_x, float at_y) {
        x.push_back(at_x);
        y.push_back(at_y);
        right.push_back(at_x + 2);
        top.push_back(at_y + 2);
    };
    for (int i = 0; i < 10000; ++i) add(float(i % 100) * 2.5f, float(i / 100) * 2.5f);
    add(0, -1e7f);
    const std::vector<float> radius(x.size(), 1.5f);
    const auto column = [](const std::vector<float>& v) { return F32{const_cast<float*>(v.data()), v.size()}; };
    std::vector<int32_t> a, b;
    const size_t near = dv::bulk::point_pairs(column(x), column(y), column(radius), 4, a, b);
    dv::bulk::Grid grid;
    grid.build(column(x), column(y), column(right), column(top), 4);
    const size_t inside = grid.pairs(column(x), column(y), {}, a, b);
    dv::code_process::print(std::to_string(near) + " near, " + std::to_string(inside) + " inside");
});
