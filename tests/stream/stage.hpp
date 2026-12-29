#pragma once
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "davinci/lib/board.hpp"
#include "davinci/lib/surface_stream.hpp"
#include "src/stream/pictures.hpp"

// What the picture tests share: a board with a view on it, streams in memory, a reader as an iPad is one, and a stand-in for NVENC.
namespace streamtest {

// What shader spot.slang draws: a pattern in one colour, and in it a rectangle of another and a white one, in the entity's own space.
struct Spot {
    dv::Vec4 ground{0, 0, 1, 1};
    dv::Vec4 rect;
    dv::Vec4 colour{1, 0, 0, 1};
    dv::Vec4 mark;
};

using Clock = std::chrono::steady_clock;

bool env_on(const char* name);
// A GPU that can take long to compile a pipeline, and counts how many it was asked for, and how many by the thread that runs the steps.
class TestDevice final : public dv::render::VulkanDevice {
public:
    explicit TestDevice(dv::render::VulkanDevice&& opened) : VulkanDevice(std::move(opened)) {}
    std::function<dv::render::DeviceHandle()> compile_pipeline(const dv::render::PipelineInfo& info, std::string* error) override;
    std::atomic<int> compiling_ms{0}, asked{0}, asked_by_the_steps{0};

private:
    const std::thread::id steps_ = std::this_thread::get_id();
};
// The GPU every test draws on, or null when this machine has none and need not have one.
TestDevice* device();
// What validation found wrong so far; empty when nothing.
std::string problems();
dv::render::Compiled compiled(const std::string& directory, const std::string& name);

// A stream in memory, and what a network would say about it.
struct Stream {
    struct Put {
        std::vector<std::byte> bytes;
        uint64_t step = 0;
        bool begins = false;
        Clock::time_point at;
    };
    std::mutex mu;
    std::vector<Put> puts;
    std::vector<uint64_t> lost;
    // Whether a reader waits for a beginning; the first one does.
    std::atomic<bool> wanted{true};
    // Without room it takes nothing.
    std::atomic<bool> room{true};
    // How long it takes a record, and whether it is taking one.
    std::atomic<int> takes_ms{0};
    std::atomic<bool> taking{false};
};

// One picture as it was before it was encoded, rows of `width` pixels.
struct Raw {
    uint32_t width = 0, height = 0;
    std::vector<uint8_t> rgba;
};

// Follows a stream as an iPad does, and keeps the picture it shows, which is never half of a step's.
class Follower {
public:
    enum class Has : uint8_t { Nothing, Video, Exact };
    struct Image {
        dv::surface::Surface surface;
        std::vector<uint8_t> rgba;
        std::vector<Has> squares;
    };
    using Decode = std::function<const Raw*(const dv::surface::Video&)>;

    explicit Follower(Decode decode);
    // Follows only what is put from now on.
    void skip(Stream& s);
    // Comes to a stream that others read already, which then has to begin for it.
    void join(Stream& s);
    // Takes what was put since the last time, as far as this step.
    void follow(Stream& s, uint64_t step = UINT64_MAX);
    // The next record that is put never arrives here.
    void lose_next() { ++to_lose_; }
    const Image& shown() const { return shown_; }
    bool exact() const;
    // Records that came and could not be used.
    size_t unusable() const { return unusable_; }

private:
    void take(std::span<const std::byte> bytes);
    void show();

    Decode decode_;
    dv::surface::Place place_;
    Image next_, shown_;
    // The step that the last record is of, and whether that one had come whole by then.
    uint64_t step_ = 0;
    bool whole_ = false, joins_ = false;
    size_t at_ = 0, to_lose_ = 0, unusable_ = 0;
};

// Decodes what RawEncoders made, so a picture whose reference is missing comes out wrong, as real video would.
class RawDecoder {
public:
    const Raw* operator()(const dv::surface::Video& v);

private:
    std::map<uint32_t, Raw> pictures_;
};

// Stands in for NVENC: its pictures are differences to an earlier one, of which it keeps as many as NVENC does.
class RawEncoders final : public dv::stream::Encoders {
public:
    std::unique_ptr<dv::stream::EncoderInput> make_input(dv::render::VulkanDevice& device, uint64_t bytes) override;
    std::unique_ptr<dv::stream::VideoEncoder> open(const dv::stream::VideoFormat& format,
                                                   std::span<const std::unique_ptr<dv::stream::EncoderInput>> inputs, std::string* why) override;
    // Sessions allowed at once, open now, and opened ever.
    std::atomic<int> most{4}, sessions{0}, opened{0};
    std::atomic<bool> alpha{false};
    std::atomic<uint32_t> bits{0};
    // How many steps go by while it makes a picture, as Stage::run counts them; back to 0 before the test waits for its pictures.
    std::atomic<uint64_t> takes_steps{0}, steps{0};
    // Whether each picture fails, and whether the GPU's memory can be read.
    std::atomic<bool> fails{false}, shares{true};
};

// A board on the main node with one screen that shows it, and the entities drawn there.
class Stage {
public:
    explicit Stage(dv::stream::Encoders* encoders = nullptr, dv::Vec2 screen = {256, 192});
    ~Stage();

    // Draws an entity on the node, into a stream of its own that is wired by hand.
    void draw_on_node(dv::Id id);
    // An entity of this size around `at`, drawn by the node.
    dv::Id spot(dv::Vec3d at, dv::Vec2 size, const Spot& look = {});
    void look_at(dv::Vec3d camera, float zoom = 1);
    // One step, and the wait until the pictures it drew are in their streams.
    void step(int count = 1);
    // A step that goes on without waiting for any picture, and a moment after it.
    void run(RawEncoders& encoders);

    Stream& stream(dv::Id id);
    const dv::stream::Picture& picture(dv::Id id);
    // The picture on the GPU, rows from the top.
    std::vector<uint8_t> pixels(dv::Id id);
    // The records put since the last call, read.
    std::vector<dv::surface::Record> records(dv::Id id);

    std::unique_ptr<dv::World> w;
    dv::board::Library lib{*w};
    // How spot() draws an entity, and another look by a shader of its own.
    dv::Hash128 patterned, flat;
    dv::Id view;
    std::unique_ptr<dv::stream::Pictures> pictures;
    // What was reported to the board; a test that expects one takes it out.
    std::vector<std::string> reports;

private:
    bool busy();

    std::map<uint64_t, std::shared_ptr<Stream>> streams_;
    std::map<uint64_t, size_t> read_;
};

} // namespace streamtest

DV_FIELDS(streamtest::Spot, ground, rect, colour, mark)
