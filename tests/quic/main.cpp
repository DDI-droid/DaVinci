#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include "step_reads_check.hpp"

[[maybe_unused]] static const bool kStepsAreChecked = fail_on_step_reads();
