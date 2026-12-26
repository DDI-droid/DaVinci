// The loops timed in the core and in Clang-REPL's code: the same text, compiled by each.
extern "C" void NAME(read)(dv::World* w, float* out) {
    float sum = 0;
    w->query<const Place>().each([&](dv::Id, const Place& p) { sum += p.x; });
    *out = sum;
}
extern "C" void NAME(write)(dv::World* w, float*) {
    w->query<Place>().each([](dv::Id, Place& p) { p.x += 1; });
}
extern "C" void NAME(write_from_another)(dv::World* w, float*) {
    w->query<const Place, Box>().each([](dv::Id, const Place& p, Box& b) { b = {p.x - 1, p.y - 1, p.x + 1, p.y + 1}; });
}
extern "C" void NAME(tracked)(dv::World* w, float*) {
    w->query<Place>().each_tracked([](dv::Id, dv::Mut<Place> p) { p->x += 1; });
}
extern "C" void NAME(mixed)(dv::World* w, float*) {
    w->query<Place, const Picked>().each([](dv::Id, Place& p, const Picked&) { p.x += 1; });
}
extern "C" void NAME(sparse)(dv::World* w, float*) {
    w->query<Picked>().each([](dv::Id, Picked& p) { p.by += 1; });
}
