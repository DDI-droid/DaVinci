#include "davinci/render/video_player.hpp"

namespace dv::render {

class VideoPlayer::Feed {};

VideoPlayer::VideoPlayer(World& w, Device& device, GpuScene& scene, Decoders decoders)
    : w_(w), device_(device), scene_(scene), decoders_(std::move(decoders)) {}

VideoPlayer::~VideoPlayer() = default;

void VideoPlayer::update(const ViewParams&) {}

void VideoPlayer::rest() {}

uint32_t VideoPlayer::decoding() const { return 0; }

} // namespace dv::render
