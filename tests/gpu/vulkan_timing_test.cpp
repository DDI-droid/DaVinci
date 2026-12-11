#include <doctest/doctest.h>

#include <optional>
#include <vector>

#include "gpu/gpu_device.hpp"
#include "render/vulkan_device.hpp"

// Step timing on the node's Vulkan device, which the R3 gate uses to say where a frame's GPU time goes.
using namespace dv::render;

namespace {

constexpr uint64_t kBufferBytes = 256;

VulkanDevice* timed_device() {
    auto* d = dynamic_cast<VulkanDevice*>(gpu::device());
    return d && d->can_time() ? d : nullptr;
}

} // namespace

TEST_CASE("vulkan timing: a timed submit names each step in record order; an untimed one has no steps") {
    VulkanDevice* d = timed_device();
    if (!d) return;
    DeviceHandle b = d->create_buffer({kBufferBytes, kUseStorage});
    REQUIRE(b);
    std::vector<std::byte> bytes(kBufferBytes, std::byte{7});

    d->set_timing(true);
    d->write_buffer(b, 0, bytes);
    d->zero_buffer(b);
    REQUIRE(d->submit(nullptr));
    std::vector<StepTime> steps = d->step_times();
    REQUIRE(steps.size() == 2);
    CHECK(steps[0].step == "copy");
    CHECK(steps[1].step == "fill");
    for (const StepTime& s : steps) CHECK(s.ms >= 0);
    if (std::optional<Invocations> n = d->invocations()) {
        CHECK(n->vertex == 0);
        CHECK(n->fragment == 0);
    }

    d->set_timing(false);
    d->zero_buffer(b);
    REQUIRE(d->submit(nullptr));
    CHECK(d->step_times().empty());
    CHECK_FALSE(d->invocations());
    d->destroy(b);
}

TEST_CASE("vulkan timing: turning timing on during a recording times from the next recording") {
    VulkanDevice* d = timed_device();
    if (!d) return;
    DeviceHandle b = d->create_buffer({kBufferBytes, kUseStorage});
    REQUIRE(b);
    d->zero_buffer(b);
    d->set_timing(true);
    d->zero_buffer(b);
    REQUIRE(d->submit(nullptr));
    CHECK(d->step_times().empty());
    d->zero_buffer(b);
    REQUIRE(d->submit(nullptr));
    CHECK(d->step_times().size() == 1);
    d->set_timing(false);
    d->destroy(b);
}
