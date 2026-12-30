#include "video_pictures.hpp"

namespace dv::render {

namespace {

struct VideoPictures final : PictureDecoder {
    Opened open(const video::File&, std::span<const std::byte>) override { return Opened::No; }
    std::shared_ptr<const DecodedPicture> decode(size_t, bool) override { return nullptr; }
};

} // namespace

std::unique_ptr<PictureDecoder> video_pictures(std::shared_ptr<SurfaceGpu>) { return std::make_unique<VideoPictures>(); }

} // namespace dv::render
