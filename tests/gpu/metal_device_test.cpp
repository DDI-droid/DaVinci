#include <doctest/doctest.h>

#include "gpu/gpu_device.hpp"

using namespace dv::render;

TEST_CASE("metal: the device takes Metal source, its clip-space y grows upward, and it reports what it can draw") {
    Device* d = gpu::device();
    if (!d) return;
    CHECK(d->code() == Code::Msl);
    CHECK_FALSE(d->clip_y_down());
    uint32_t always = kFeatureCompute | kFeatureIndirect | kFeatureDepth | kFeaturePersistent;
    CHECK((d->features() & always) == always);
    CHECK((d->features() & kFeatureTextureSource) == 0);
}
