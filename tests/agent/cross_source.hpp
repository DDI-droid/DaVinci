#pragma once

inline constexpr const char* kCrossSource = R"CPP(
#include "davinci/arena.hpp"
#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"
#include "agent/api.hpp"
static_assert(char(-1) < 0);
static_assert(sizeof(dv::World) == 1592 && alignof(dv::World) == 8);
static_assert(sizeof(dv::Arena) == 10992 && alignof(dv::Arena) == 8);
static_assert(sizeof(dv::Store) == 1152 && alignof(dv::Store) == 32);
static_assert(sizeof(dv::Payloads) == 576 && alignof(dv::Payloads) == 8);
static_assert(sizeof(dv::Handle) == 8 && alignof(dv::Handle) == 8);
static_assert(sizeof(dv::Commands) == 56 && alignof(dv::Commands) == 8);
static_assert(sizeof(dv::Query<dv::StepRate>) == 160 && alignof(dv::Query<dv::StepRate>) == 8);
static_assert(sizeof(std::atomic<uint64_t>) == 8 && alignof(std::atomic<uint64_t>) == 8);
static_assert(sizeof(std::atomic<void*>) == 8 && alignof(std::atomic<void*>) == 8);
dv::code_process::system("cross", [](dv::World& w) {
    w.query<dv::StepRate>().each_tracked([](dv::Id, dv::Mut<dv::StepRate> rate) { rate->hz += 1; });
});
)CPP";
