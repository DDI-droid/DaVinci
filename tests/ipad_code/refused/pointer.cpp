// expect: a component can't hold a pointer: hold the entity's Id
#include "agent/api.hpp"

struct Points {
    int* at = nullptr;
};
DV_FIELDS(Points, at)

dv::code_process::system("points", [](dv::World& w) { w.query<Points>().each([](dv::Id, Points& p) { ++*p.at; }); });
