#pragma once
#include <cstdint>

#include "davinci/world.hpp"

// What the test code process answers, besides what every code process does.
namespace agent_test {

enum Call : uint32_t {
    // Answers with the call's own bytes.
    kEcho = 1,
    // A Counter write in place: the element's id, then the new value.
    kWrite = 2,
    // Names the behavior in its bytes as running, then crashes.
    kCrash = 3,
    // Names the behavior (u64) as running, sleeps the milliseconds (u32), then answers.
    kSleep = 4,
    // Answers with as many bytes as it is asked for (u64), byte i being i mod kPattern.
    kBig = 5,
    // Answers with a command buffer of n (u64) commands of kind kNumbered, command i carrying i and `pad` (u32) bytes.
    kCommands = 6,
    // Answers with the process's open descriptors, one "fd target" line each.
    kDescriptors = 7,
    // Answers in parts that never end, each `bytes` (u32) long, `sleep` (u32) ms apart.
    kEndlessParts = 8,
    // Records a fault on the thread that takes its turn, then hangs, like a process writing its core dump.
    kFaultAndHang = 9,
};

constexpr uint16_t kNumbered = 1;

constexpr uint32_t kPattern = 251;

struct Counter {
    uint64_t value = 0;
};

// What the systems of a random plan read and write.
struct A {
    uint64_t v = 0;
};
struct B {
    uint64_t v = 0;
};
struct C {
    uint64_t v = 0;
};
struct D {
    uint64_t v = 0;
};

} // namespace agent_test

DV_FIELDS(agent_test::Counter, value)
DV_FIELDS(agent_test::A, v)
DV_FIELDS(agent_test::B, v)
DV_FIELDS(agent_test::C, v)
DV_FIELDS(agent_test::D, v)

// For a snippet's top level: adds the systems of the random plan with this seed, which take a while and end the process if two that clash overlap.
extern "C" void agent_test_add_plan(uint32_t seed);
