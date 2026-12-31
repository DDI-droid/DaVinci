#pragma once

inline constexpr const char* kCrossSource = R"CPP(
#include "davinci/framework.hpp"
#include "agent/api.hpp"
dv::code_process::system("cross", [](dv::World& w) {
    w.query<dv::StepRate>().each_tracked([](dv::Id, dv::Mut<dv::StepRate> rate) { rate->hz += 1; });
});
)CPP";
