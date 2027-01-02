#pragma once
#include <cstdint>

#include "davinci/framework.hpp"

namespace dv::voice {

struct Words {
    Hash128 text;
    uint8_t final = 0, talking = 0;
};

struct Speak {
    uint64_t number = 0;
    Hash128 text;
};

struct Hush {
    uint8_t reserved = 0;
};

struct Spoken {
    uint64_t number = 0;
    Hash128 text;
};

void register_types(World& w);

} // namespace dv::voice

DV_FIELDS(dv::voice::Words, text, final, talking)
DV_FIELDS(dv::voice::Speak, number, text)
DV_FIELDS(dv::voice::Hush, reserved)
DV_FIELDS(dv::voice::Spoken, number, text)
