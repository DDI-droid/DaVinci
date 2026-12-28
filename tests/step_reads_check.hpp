#pragma once
#include <doctest/doctest.h>

#include <string>

#include "davinci/step_reads.hpp"

// From here on a test fails when one of its steps reads a file. Each test program calls it before its tests.
inline bool fail_on_step_reads() {
    dv::on_step_read = [](const char* what) { FAIL_CHECK("a step reads " << std::string(what)); };
    return true;
}
