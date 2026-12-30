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
    // Asked of the view: how often it is to halve a picture's sides.
    uint32_t halvings = 0;
};

// Runs on the loader's threads, so it uses only what it is given.
using PayloadView = std::function<bool(std::span<const std::byte> payload, GpuData& out, std::string& error)>;
// How many bytes that will be, found without making it.
using PayloadSize = std::function<uint64_t(std::span<const std::byte> payload)>;

// "bytes" binds a payload as it is; "dv.image.rgba" decodes an image into a working-space texture, of 8 bits a channel where its file has no more, P3 tags honoured; "dv.model.mesh" and "dv.model.pictures" are a model's.
class PayloadViews {
public:
    PayloadViews();
    // Without a size of its own, what it makes is taken to be as large as the payload.
    void add(std::string name, PayloadView view, PayloadSize size = {});
    const PayloadView* find(std::string_view name) const;
    uint64_t size(std::string_view name, std::span<const std::byte> payload) const;

private:
    struct View {
        PayloadView make;
        PayloadSize size;
    };
    std::map<std::string, View, std::less<>> views_;
};

} // namespace dv::render
