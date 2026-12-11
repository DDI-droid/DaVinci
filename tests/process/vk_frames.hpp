#pragma once
// The node's side of the Vulkan hook tests: whether this machine can export dmabufs, and what a frame holds.
#include <doctest/doctest.h>

#include <linux/dma-buf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <filesystem>

#include "davinci/process/display.hpp"

namespace dv::process::test {

constexpr uint64_t kLinear = 0; // DRM_FORMAT_MOD_LINEAR

struct Pixel {
    uint8_t b, g, r;
    bool operator==(const Pixel&) const = default;
};

// A device that can export dmabufs: lavapipe through udmabuf, or a GPU's render node.
// CI sets DV_REQUIRE_VKHOOK, so there one missing fails instead of skipping.
inline bool can_export() {
    if (::access("/dev/udmabuf", R_OK | W_OK) == 0 || std::filesystem::exists("/dev/dri/renderD128")) return true;
    REQUIRE_FALSE(std::getenv("DV_REQUIRE_VKHOOK"));
    MESSAGE("no /dev/udmabuf or render node: Vulkan hook tests skipped");
    return false;
}

// The first pixel of a frame, read from its dmabuf as the CPU sees it.
inline Pixel first_pixel(const display::ReceivedFrame& f) {
    REQUIRE(f.frame.modifier == kLinear);
    size_t size = f.frame.offsets[0] + size_t(f.frame.strides[0]) * f.frame.height;
    int fd = f.fds[0].get();
    void* map = ::mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
    REQUIRE(map != MAP_FAILED);
    dma_buf_sync sync{DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
    ::ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
    const auto* p = static_cast<const uint8_t*>(map) + f.frame.offsets[0];
    Pixel pixel{p[0], p[1], p[2]};
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    ::ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
    ::munmap(map, size);
    return pixel;
}

} // namespace dv::process::test
