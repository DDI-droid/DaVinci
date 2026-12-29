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

// Runs on the loader's threads, so it uses only what it is given.
using PayloadView = std::function<bool(std::span<const std::byte> payload, GpuData& out, std::string& error)>;

// "bytes" binds a payload as it is; "dv.image.rgba" decodes an image into a working-space texture, P3 tags honoured; "dv.model.mesh" and "dv.model.pictures" are a model's.
class PayloadViews {
public:
    PayloadViews();
    void add(std::string name, PayloadView view);
    const PayloadView* find(std::string_view name) const;

private:
    std::map<std::string, PayloadView, std::less<>> views_;
};

} // namespace dv::render
