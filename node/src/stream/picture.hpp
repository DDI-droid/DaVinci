#pragma once
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "davinci/lib/surface_stream.hpp"
#include "encoder.hpp"
#include "passes.hpp"
#include "records.hpp"
#include "squares.hpp"

// One entity's picture on its way to the iPad: its surface on the GPU, and the thread that packs, encodes and hands on its records.
namespace dv::stream {

// How a picture goes out just now.
struct Sending {
    // Its moving parts go as video while the node has an encoder free.
    bool encoder = false;
    float rate = 60;
    // 0: by the video's size.
    uint32_t bits_per_second = 0;
    // The most pixels along a side of a surface while something moves in it; 0: any.
    uint32_t video_side = 0;
    SwitchRule rule;
    // The step as the rule counts, without those in which a change waited to be drawn.
    uint64_t counted = 0;
};

class Picture {
public:
    // `encoders` may be null: then everything goes exactly.
    Picture(render::VulkanDevice& device, const Passes& passes, Encoders* encoders, std::unique_ptr<Records> records);
    ~Picture();
    Picture(const Picture&) = delete;
    Picture& operator=(const Picture&) = delete;

    // The thread that steps the world calls all of these; none of them waits for the GPU.

    // Hears whether a reader needs a beginning and what was lost on the way.
    void listen();
    // Whether a drawing made now would go out at once.
    bool free() const;
    // Asks its thread to end, and says whether it has: then destroying the picture waits for nothing.
    bool end();
    // Whether nothing is on its way out, so the surface can be another one.
    bool idle() const;
    // Starts a new surface; the iPad shows the old one until this one is whole. Only while idle.
    bool begin(surface::Surface next, const Sending& how);
    const surface::Surface& surface() const { return surface_; }
    // Takes what was drawn into the top left of `drawn` as the surface's pixels at this step, and sends what changed. It is linear light, or `encoded` on sRGB's curve already.
    bool take(render::DeviceHandle drawn, uint64_t step, const Sending& how, std::string* error, bool encoded = false);
    // Sends exactly what is still by now, and what the iPad lacks.
    void sharpen(const Sending& how);
    // Whether what keeps changing goes as video, so it is sent at the video's rate.
    bool plays(const Sending& how) const { return how.encoder && !refused_.load(std::memory_order_relaxed); }
    // Whether something moves in it that goes as video, or would if an encoder were free.
    bool moves(const Sending& how) const;
    // The video it goes on in, or null while it has none.
    const VideoFormat* video() const { return video_ ? &video_->format : nullptr; }
    // Gives back what it has on the GPU; it goes on with a new surface. Only while idle.
    void drop();
    // The surface's pixels on the GPU.
    render::DeviceHandle pixels() const { return pixels_; }
    // Why it has no encoder though code asked for one; told once, until it has had one.
    std::string problem();

private:
    using Clock = std::chrono::steady_clock;
    static constexpr size_t kShots = 2;

    // A video of one size: its inputs, one for each shot, and its session while something moves.
    struct Video {
        VideoFormat format;
        std::vector<std::unique_ptr<EncoderInput>> inputs;
        std::unique_ptr<VideoEncoder> encoder;
    };
    // One drawing, or one copy of still squares, from the GPU to the records.
    struct Shot {
        render::DeviceHandle asks = render::kNoHandle;
        render::ReadBack found, copied;
        std::atomic<bool> busy{false};
        size_t number = 0;
        uint64_t sending = 0, step = 0;
        bool drawn = false;
        std::vector<uint32_t> asked;
        surface::Surface surface;
        Sending how;
        std::shared_ptr<Video> video;
    };
    // What a record held, to know what is missing when it is lost.
    struct Sent {
        uint64_t record = 0;
        uint32_t picture = 0;
        std::vector<uint32_t> squares;
    };

    bool make_buffers(uint64_t bytes, uint32_t squares);
    void drop_buffers();
    void fit_video(const surface::Surface& s, const Sending& how);
    void clear_inputs();
    void drop_inputs();
    void refuse(const std::string& why);
    bool waits() const;
    Shot* next_shot();
    Buffers buffers(const Shot& shot) const { return {shot.asks, pixels_, found_, shot.copied.buffer}; }
    void ask(Shot& shot);
    bool send_shot(Shot& shot, const Layout& layout, render::DeviceHandle drawn, std::string* error);

    void run(std::stop_token stop);
    Shot* next_queued(std::stop_token stop);
    void stop_playing();
    void process(Shot& shot);
    std::vector<uint32_t> changed_squares(const Shot& shot);
    std::vector<uint32_t> encode(const Shot& shot);
    std::vector<uint32_t> exact_squares(const Shot& shot, const std::vector<uint32_t>& changed, const std::vector<uint32_t>& moving);
    bool has_encoder(const Shot& shot);
    void pack(const Shot& shot, const std::vector<uint32_t>& squares, size_t most);
    bool put_squares(const Shot& shot, std::span<const surface::Square> squares);
    bool put(std::vector<std::byte> record, uint64_t step, bool begins, uint32_t picture, std::vector<uint32_t> squares);

    render::VulkanDevice& device_;
    const Passes& passes_;
    Encoders* encoders_;
    std::unique_ptr<Records> records_;

    // The stepping thread's own.
    surface::Surface surface_;
    render::DeviceHandle pixels_ = render::kNoHandle, found_ = render::kNoHandle;
    uint64_t pixel_bytes_ = 0;
    uint32_t square_room_ = 0;
    bool first_ = true;
    std::shared_ptr<Video> video_;
    std::vector<render::DeviceHandle> input_buffers_;
    std::array<Shot, kShots> shots_;
    size_t next_ = 0;
    uint64_t taken_at_ = 0;

    // The picture's own thread's: the video that has an encoder, and when that last had something to do.
    std::shared_ptr<Video> playing_;
    Clock::time_point encoded_at_{};
    uint32_t pictures_ = 0;
    // The square after the last one that went exactly.
    uint32_t turn_ = 0;

    std::atomic<bool> refused_{false}, encoding_{false}, ended_{false};

    // Both threads'.
    mutable std::mutex mu_;
    std::condition_variable_any wake_;
    std::deque<Shot*> queue_;
    Squares squares_;
    bool alpha_ = false;
    // The next record begins, and the next video picture needs none before it.
    bool begins_ = true, from_nothing_ = true;
    uint32_t lost_picture_ = 0;
    uint64_t records_put_ = 0;
    std::deque<Sent> sent_;
    Clock::time_point refused_at_{};
    bool told_ = false;
    std::string problem_;

    std::jthread thread_;
};

} // namespace dv::stream
