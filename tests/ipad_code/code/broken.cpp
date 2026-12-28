#include <vector>

#include "agent/api.hpp"
#include "davinci/bulk.hpp"
#include "fall.hpp"

struct Late {
    int32_t n = 0;
};
DV_FIELDS(Late, n)

// Each of these writes a value and makes an entity, then never gets to its end.
void begin(dv::World& w) {
    w.query<dv::Placement>().each([](dv::Id, dv::Placement& p) { p.pos.x += 1; });
    w.create(dv::root(w));
}

dv::code_process::system("endless", [](dv::World& w) {
    begin(w);
    for (volatile int i = 0;; i = i + 1) {}
});

dv::code_process::system("endless calls", [](dv::World& w) {
    begin(w);
    while (w.step_number() + 1) {}
});

dv::code_process::system("crash", [](dv::World& w) {
    begin(w);
    __builtin_trap();
});

dv::code_process::system("far off", [](dv::World& w) {
    begin(w);
    *reinterpret_cast<volatile int*>(uintptr_t(w.step_number() + 0x7ffffff0)) = 1;
});

dv::code_process::system("nothing there", [](dv::World& w) {
    begin(w);
    w.write<falling::Falls>(dv::root(w))->speed = 1;
});

dv::code_process::system("hoards", [](dv::World& w) {
    begin(w);
    std::vector<int*> all;
    while (true) {
        all.push_back(new int[1 << 22]);
        all.back()[0] = int(all.size());
    }
});

dv::code_process::system("wild index", [](dv::World& w) {
    begin(w);
    float value = 1;
    int32_t far = 1 << 30;
    dv::bulk::scatter_add({&value, 1}, {&far, 1}, {&value, 1});
});

// Rows that lie in the column that is written, as when its memory was given away too early: the first write makes the next row a wild one.
std::vector<int32_t> next_rows() {
    std::vector<int32_t> rows(64);
    for (int32_t i = 0; i < 64; ++i) rows[size_t(i)] = (i + 1) % 64;
    return rows;
}

dv::code_process::system("dangling scatter", [](dv::World& w) {
    begin(w);
    std::vector<int32_t> rows = next_rows();
    std::vector<float> ones(64, 1);
    dv::bulk::scatter_add({reinterpret_cast<float*>(rows.data()), 64}, {rows.data(), 64}, {ones.data(), 64});
});

dv::code_process::system("dangling gather", [](dv::World& w) {
    begin(w);
    std::vector<int32_t> rows = next_rows();
    std::vector<float> ones(64, 1);
    dv::bulk::gather({reinterpret_cast<float*>(rows.data()) + 1, 63}, {ones.data(), 64}, {rows.data(), 63});
});

dv::code_process::system("no stride", [](dv::World& w) {
    begin(w);
    float value = 1;
    dv::bulk::add_s({&value, size_t(1) << 31, 0}, 1);
});

dv::code_process::system("late component", [](dv::World& w) {
    begin(w);
    dv::detail::add_type<Late>();
});

constexpr size_t kCrowd = 30000;

// All of them at one point.
dv::code_process::system("crowd", [](dv::World& w) {
    begin(w);
    std::vector<float> at(kCrowd), radius(kCrowd, 1);
    std::vector<int32_t> a, b;
    dv::bulk::point_pairs({at.data(), kCrowd}, {at.data(), kCrowd}, {radius.data(), kCrowd}, 4, a, b);
});

// All of them in one cell, and none near another.
dv::code_process::system("crowded cell", [](dv::World& w) {
    begin(w);
    std::vector<float> at(kCrowd);
    for (size_t i = 0; i < kCrowd; ++i) at[i] = float(i) * 0.01f;
    std::vector<int32_t> a, b;
    dv::bulk::point_pairs({at.data(), kCrowd}, {at.data(), kCrowd}, {}, 1000, a, b);
});

// Boxes in one cell, and points beside them.
dv::code_process::system("crowded grid", [](dv::World& w) {
    begin(w);
    std::vector<float> at(kCrowd), beside(kCrowd, 1);
    const dv::bulk::F32 all{at.data(), kCrowd}, none{beside.data(), kCrowd};
    dv::bulk::Grid grid;
    grid.build(all, all, all, all, 4);
    std::vector<int32_t> points, boxes;
    grid.pairs(none, none, {}, points, boxes);
});

dv::code_process::system("boxes everywhere", [](dv::World& w) {
    begin(w);
    std::vector<float> low(kCrowd), high(kCrowd, 60);
    dv::bulk::Grid grid;
    grid.build({low.data(), kCrowd}, {low.data(), kCrowd}, {high.data(), kCrowd}, {high.data(), kCrowd}, 1);
});
