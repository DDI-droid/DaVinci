#include <doctest/doctest.h>

// Built with the core's flags: where FMA exists (the GB10, Apple silicon), a fused multiply-add would round once.
TEST_CASE("core: a multiply and an add round separately on every device, never fused") {
    volatile float a = 1.0f + 0x1p-13f, b = 1.0f - 0x1p-13f, c = -1.0f;
    const float product_then_sum = a * b + c;
    CHECK(product_then_sum == 0.0f);
}
