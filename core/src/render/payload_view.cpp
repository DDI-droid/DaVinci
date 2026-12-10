#include "davinci/render/payload_view.hpp"

#include <stb_image.h>

#include <string_view>

#include "davinci/render/colour.hpp"
#include "image_tags.hpp"

namespace dv::render {

namespace {

bool bytes_view(std::span<const std::byte> payload, GpuData& out, std::string&) {
    out.kind = Kind::Buffer;
    out.bytes.assign(payload.begin(), payload.end());
    return true;
}

constexpr int kRgba = 4;
// stb_image's refusal at the header of an image too large to decode; only a side past kMaxTexturePixels brings it.
constexpr std::string_view kStbTooLarge = "too large";

bool too_large_to_decode() {
    const char* why = stbi_failure_reason();
    return why && why == kStbTooLarge;
}

// Decoded straight from the payload, once its header says it fits a texture; 16-bit images keep their precision.
bool image_view(std::span<const std::byte> payload, GpuData& out, std::string& error) {
    const auto* data = reinterpret_cast<const stbi_uc*>(payload.data());
    int len = int(payload.size()), width = 0, height = 0, channels = 0;
    bool known = stbi_info_from_memory(data, len, &width, &height, &channels);
    if (!known && !too_large_to_decode()) {
        error = "the payload is not an image";
        return false;
    }
    if (!known || width < 1 || height < 1 || uint32_t(width) > kMaxTexturePixels || uint32_t(height) > kMaxTexturePixels) {
        error = "the image is larger than a texture can be";
        return false;
    }
    Primaries primaries = image_primaries(payload);
    size_t values = size_t(width) * size_t(height) * kRgba;
    if (stbi_is_16_bit_from_memory(data, len)) {
        stbi_us* px = stbi_load_16_from_memory(data, len, &width, &height, &channels, kRgba);
        if (px) out.bytes = srgb16_to_working(std::span<const uint16_t>(px, values), primaries);
        stbi_image_free(px);
        if (!px) error = "the image does not decode";
    } else {
        stbi_uc* px = stbi_load_from_memory(data, len, &width, &height, &channels, kRgba);
        if (px) out.bytes = srgb8_to_working(std::span<const uint8_t>(px, values), primaries);
        stbi_image_free(px);
        if (!px) error = "the image does not decode";
    }
    if (out.bytes.empty()) return false;
    out.kind = Kind::Texture;
    out.width = uint32_t(width);
    out.height = uint32_t(height);
    out.format = kWorkingFormat;
    return true;
}

} // namespace

PayloadViews::PayloadViews() {
    add(kBytesView, bytes_view);
    add(kImageView, image_view);
}

void PayloadViews::add(std::string name, PayloadView view) { views_[std::move(name)] = std::move(view); }

const PayloadView* PayloadViews::find(std::string_view name) const {
    auto it = views_.find(name);
    return it == views_.end() ? nullptr : &it->second;
}

} // namespace dv::render
