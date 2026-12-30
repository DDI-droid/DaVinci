#pragma once
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "davinci/lib/media.hpp"
#include "davinci/lib/video_file.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "davinci/render/world_data.hpp"

namespace dv::render {

// One decoded picture, upright.
class DecodedPicture {
public:
    virtual ~DecodedPicture() = default;
    // Its texture for the device that draws, which the caller destroys.
    virtual DeviceHandle texture(Device& device) const = 0;
};

// What decodes one video on this platform, on the one thread that asks.
class PictureDecoder {
public:
    // Hdr: its light goes beyond white, and nothing here brings that into normal colours.
    enum class Opened { Yes, TooMany, Hdr, No };
    virtual ~PictureDecoder() = default;
    // Begins this file, or begins it again; both stay as long as the decoder.
    virtual Opened open(const video::File& file, std::span<const std::byte> bytes) = 0;
    // The file's next picture, or a key picture, its sides halved so often. Nothing when it can't be decoded, or when no size is wanted as it only leads on to another.
    virtual std::shared_ptr<const DecodedPicture> decode(size_t picture, std::optional<uint32_t> halvings) = 0;
};

// Shows the videos that this device draws; each in view has a thread that decodes its pictures before they are due, so no frame waits. Called only on the thread that steps the board.
class VideoPlayer {
public:
    // Gives a decoder for one more video, or null while there can't be one yet.
    using Decoders = std::function<std::unique_ptr<PictureDecoder>()>;

    // Everything given outlives it.
    VideoPlayer(World& w, Device& device, GpuScene& scene, Decoders decoders);
    ~VideoPlayer();
    VideoPlayer(const VideoPlayer&) = delete;
    VideoPlayer& operator=(const VideoPlayer&) = delete;

    // Gives the scene the pictures for the frame that is drawn next, while the GPU has at most the last one left to do.
    void update(const ViewParams& view);
    // Decodes nothing until the next update: no frame shows it, or the app is about to be suspended.
    void rest();
    // The videos that have a decoder open.
    uint32_t decoding() const;

private:
    class Feed;
    static constexpr size_t kNone = ~size_t(0);
    struct Shown {
        Hash128 source;
        // Known from the first look into the file on.
        std::shared_ptr<const video::File> file;
        std::string problem;
        std::unique_ptr<Feed> feed;
        // What the scene shows: which picture of the file, and its texture. The one before may still be drawn by the GPU.
        size_t place = kNone;
        // The picture that is due, if it can't be decoded.
        size_t gave_up = kNone;
        // How often the one that is shown is halved, and those that are asked for.
        uint32_t halvings = 0, asked = 0;
        DeviceHandle texture = kNoHandle;
        std::shared_ptr<const DecodedPicture> picture, before;
        std::chrono::steady_clock::time_point seen;
    };

    // Whether this device draws it, also while a node that is told to has no picture of it.
    bool draws(Id id) const;
    // Whether the scene shows this player's picture of it.
    bool shows(Id id, const Shown& s) const;
    void learn(Id id, Shown& s);
    void read_another(Shown& s, Hash128 source);
    void follow(Id id, const video::Video& v, double halvings, Shown& s);
    std::unique_ptr<Feed> open_feed(Id id, const Shown& s);
    void show(Id id, Shown& s, size_t place, uint32_t halvings, std::shared_ptr<const DecodedPicture> picture);
    void take_away(Id id, Shown& s);
    void end(std::unique_ptr<Feed> feed);
    void drop_unseen(std::chrono::steady_clock::time_point now);

    World& w_;
    Device& device_;
    GpuScene& scene_;
    Decoders decoders_;
    std::map<uint64_t, Shown> shown_;
    // Those no longer needed, until their threads have ended.
    std::vector<std::unique_ptr<Feed>> ending_;
};

} // namespace dv::render
