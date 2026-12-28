#pragma once
#include <cstring>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

#include "davinci/lib/surface_stream.hpp"

namespace streamtest {

// One picture of a video as it was before it was encoded, rows of `width` pixels.
struct Decoded {
    uint32_t width = 0;
    const uint8_t* rgba = nullptr;
};

// A follower's picture in memory, and what it showed.
class MemoryPicture final : public dv::surface::Picture {
public:
    using Decode = std::function<std::optional<Decoded>(const dv::surface::Video&)>;
    struct Shown {
        dv::surface::Head head;
        std::vector<uint8_t> rgba;
    };

    explicit MemoryPicture(Decode decode = {}) : decode_(std::move(decode)) {}

    void begin(const dv::surface::Surface& s) override { next_.assign(stride(s) * s.height, 0); }

    bool draw(const dv::surface::Surface& s, std::span<const dv::surface::Square> squares) override {
        for (const dv::surface::Square& q : squares) {
            const dv::surface::Area a = dv::surface::square_area(s.width, s.height, q.index);
            if (!dv::surface::unpack(q.packed, a.width, a.height, at(s, a.x, a.y), stride(s))) return false;
        }
        return true;
    }

    bool draw(const dv::surface::Surface& s, const dv::surface::Video& video) override {
        const std::optional<Decoded> picture = decode_ ? decode_(video) : std::nullopt;
        if (!picture) return false;
        for (uint32_t i : video.squares) {
            const dv::surface::Area a = dv::surface::square_area(s.width, s.height, i);
            for (uint32_t y = a.y; y < a.y + a.height; ++y)
                std::memcpy(at(s, a.x, y), picture->rgba + (size_t(y) * picture->width + a.x) * dv::surface::kPixelBytes, size_t(a.width) * dv::surface::kPixelBytes);
        }
        return true;
    }

    bool show(const dv::surface::Head& head) override {
        if (works) shown.push_back({head, next_});
        return works;
    }

    // Every picture shown so far, the newest last.
    std::vector<Shown> shown;
    // Like a GPU, it may stop showing any.
    bool works = true;

private:
    static size_t stride(const dv::surface::Surface& s) { return size_t(s.width) * dv::surface::kPixelBytes; }
    uint8_t* at(const dv::surface::Surface& s, uint32_t x, uint32_t y) { return next_.data() + y * stride(s) + size_t(x) * dv::surface::kPixelBytes; }

    Decode decode_;
    std::vector<uint8_t> next_;
};

} // namespace streamtest
