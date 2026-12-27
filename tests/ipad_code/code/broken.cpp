#include <vector>

#include "agent/api.hpp"
#include "davinci/bulk.hpp"
#include "fall.hpp"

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
