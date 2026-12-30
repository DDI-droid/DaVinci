#include "davinci/render/payload_view.hpp"

#include <stb_image.h>

#include <algorithm>

#include "davinci/render/colour.hpp"
#include "davinci/render/device.hpp"
#include "davinci/render/model_look.hpp"
#include "image_tags.hpp"

namespace dv::render {

namespace {

bool bytes_view(std::span<const std::byte> payload, GpuData& out, std::string&) {
    out.kind = Kind::Buffer;
    out.bytes.assign(payload.begin(), payload.end());
    return true;
}

constexpr int kRgba = 4;
constexpr const char* kTooLarge = "the image is larger than a texture can be";

// Decoded straight from the payload, once its header says it fits a texture; 16-bit images keep their precision.
bool image_view(std::span<const std::byte> payload, GpuData& out, std::string& error) {
    const auto* data = reinterpret_cast<const stbi_uc*>(payload.data());
    int len = int(payload.size()), width = 0, height = 0, channels = 0;
    if (!stbi_info_from_memory(data, len, &width, &height, &channels)) {
        // stb_image refuses at its header a PNG past a gigabyte decoded, which only a side past a texture's brings.
        uint32_t png_width = 0, png_height = 0;
        bool oversized = png_size(payload, png_width, png_height) && std::max(png_width, png_height) > kMaxTexturePixels;
        error = oversized ? kTooLarge : "the payload is not an image";
        return false;
    }
    if (width < 1 || height < 1 || uint32_t(width) > kMaxTexturePixels || uint32_t(height) > kMaxTexturePixels) {
        error = kTooLarge;
        return false;
    }
    Primaries primaries = image_primaries(payload);
    size_t values = size_t(width) * size_t(height) * kRgba;
    if (stbi_is_16_bit_from_memory(data, len)) {
        stbi_us* px = stbi_load_16_from_memory(data, len, &width, &height, &channels, kRgba);
        if (px) out.bytes = srgb16_to_working(std::span<const uint16_t>(px, values), uint32_t(width), out.halvings, primaries);
        stbi_image_free(px);
        out.format = kWorkingFormat;
        if (!px) error = "the image does not decode";
    } else {
        stbi_uc* px = stbi_load_from_memory(data, len, &width, &height, &channels, kRgba);
        if (px) out.bytes = srgb8_to_working(std::span<const uint8_t>(px, values), uint32_t(width), out.halvings, primaries);
        stbi_image_free(px);
        out.format = Format::RGBA8Srgb;
        if (!px) error = "the image does not decode";
    }
    if (out.bytes.empty()) return false;
    out.kind = Kind::Texture;
    out.width = halved(uint32_t(width), out.halvings);
    out.height = halved(uint32_t(height), out.halvings);
    return true;
}

uint64_t image_bytes(std::span<const std::byte> payload) {
    const auto* data = reinterpret_cast<const stbi_uc*>(payload.data());
    const int len = int(payload.size());
    int width = 0, height = 0, channels = 0;
    if (!stbi_info_from_memory(data, len, &width, &height, &channels)) return 0;
    return uint64_t(width) * uint64_t(height) * bytes_per_pixel(stbi_is_16_bit_from_memory(data, len) ? kWorkingFormat : Format::RGBA8Srgb);
}

} // namespace

PayloadViews::PayloadViews() {
    add(kBytesView, bytes_view);
    add(kImageView, image_view, image_bytes);
    add(kModelMeshView, model_mesh_view);
    add(kModelPicturesView, model_pictures_view, model_pictures_bytes);
}

void PayloadViews::add(std::string name, PayloadView view, PayloadSize size) { views_[std::move(name)] = {std::move(view), std::move(size)}; }

const PayloadView* PayloadViews::find(std::string_view name) const {
    auto it = views_.find(name);
    return it == views_.end() ? nullptr : &it->second.make;
}

uint64_t PayloadViews::size(std::string_view name, std::span<const std::byte> payload) const {
    const auto it = views_.find(name);
    return it == views_.end() || !it->second.size ? payload.size() : it->second.size(payload);
}

} // namespace dv::render
