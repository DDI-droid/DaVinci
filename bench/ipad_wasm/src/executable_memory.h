#pragma once
#include <cstdint>

// How many bytes of this process may run as code. A JIT makes it grow.
uint64_t executable_bytes();
