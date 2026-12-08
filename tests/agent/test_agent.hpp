#pragma once
#include <cstdint>

#include "davinci/world.hpp"

// What the test agent process answers, besides what every agent process does.
namespace agent_test {

enum Call : uint32_t {
    // Answers with the call's own bytes.
    kEcho = 1,
    // A Counter write in place: the element's id, then the new value.
    kWrite = 2,
    // Names the behavior in its bytes as running, then crashes.
    kCrash = 3,
    // Sleeps the milliseconds in its bytes, then answers.
    kSleep = 4,
};

struct Counter {
    uint64_t value = 0;
};

} // namespace agent_test

DV_FIELDS(agent_test::Counter, value)
