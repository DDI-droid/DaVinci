#include "davinci/render/payload_view.hpp"

#include "davinci/lib/media.hpp"
#include "davinci/render/colour.hpp"

namespace dv::render {

namespace {

bool bytes_view(std::span<const std::byte> payload, GpuData& out, std::string&) {
    out.kind = Kind::Buffer;
    out.bytes.assign(payload.begin(), payload.end());
    return true;
}

bool image_view(std::span<const std::byte> payload, GpuData& out, std::string& error) {
    std::vector<uint8_t> rgba;
    uint32_t width = 0, height = 0;
    if (!image::decode_rgba(std::vector<std::byte>(payload.begin(), payload.end()), rgba, width, height)) {
        error = "the payload is not an image";
        return false;
    }
    if (width > kMaxTexturePixels || height > kMaxTexturePixels) {
        error = "the image is larger than a texture can be";
        return false;
    }
    out.kind = Kind::Texture;
    out.width = width;
    out.height = height;
    out.format = kWorkingFormat;
    out.bytes = srgb8_to_working(rgba);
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
