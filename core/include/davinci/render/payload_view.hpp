#pragma once
#include <functional>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "davinci/render/description.hpp"

// How a device turns a payload into GPU data for a description that binds it through a named view.
namespace dv::render {

constexpr const char* kBytesView = "bytes";
constexpr const char* kImageView = "dv.image.rgba";

// A buffer's bytes, or a texture's tightly packed pixels.
struct GpuData {
    Kind kind = Kind::Buffer;
    std::vector<std::byte> bytes;
    uint32_t width = 0, height = 0;
    Format format = kWorkingFormat;
};

using PayloadView = std::function<bool(std::span<const std::byte> payload, GpuData& out, std::string& error)>;

// The views a device knows. "bytes" binds a payload as a buffer as it is; "dv.image.rgba" decodes an image into a
// texture in the working space, reading untagged images as sRGB.
class PayloadViews {
public:
    PayloadViews();
    void add(std::string name, PayloadView view);
    const PayloadView* find(std::string_view name) const;

private:
    std::map<std::string, PayloadView, std::less<>> views_;
};

} // namespace dv::render
