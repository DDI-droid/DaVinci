#pragma once
#include <sys/types.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "davinci/lib/surface_stream.hpp"
#include "davinci/process/display.hpp"
#include "davinci/process/fd.hpp"
#include "davinci/process/keeper.hpp"
#include "gpu.hpp"
#include "picture.hpp"

namespace dv::stream {

// The pictures of programs: one thread takes every program's frames as they come, whatever the steps do, and gives each buffer back at once.
class ProgramPictures {
public:
    // Whose frames: those of a program's window, or those its Vulkan hook takes.
    struct From {
        Id program;
        bool hook = false;
        auto operator<=>(const From&) const = default;
    };
    // How a stream shows them.
    struct Show {
        From from;
        // The part of the entity they cover, in its own units; when empty, a unit for each pixel from where it is.
        Vec2 min, max;
        // Whether they are sent now, because a view shows them.
        bool seen = false;
        PictureStream settings;
        // The most pictures a second that whoever sees them can show.
        float rate = 60;
    };
    using OpenStream = std::function<std::unique_ptr<Records>(Id stream)>;
    using OpenGpu = std::function<Gpu(const std::string& shaders)>;

    // `shaders` is the build's folder of compiled shaders. No GPU is opened before a stream first shows a program; tests open one of their own.
    explicit ProgramPictures(std::string shaders, OpenGpu open = open_gpu);
    ~ProgramPictures();
    ProgramPictures(const ProgramPictures&) = delete;
    ProgramPictures& operator=(const ProgramPictures&) = delete;

    // Reads the frames of a program that has just started, from the display's channel or the hook's. Any thread.
    void read(From from, process::Fd channel);
    // What dv.processes needs of them.
    process::Windows windows();

    // The streams that show programs from now on, by their entity; with each step, and it waits for nothing.
    void follow(const std::map<uint64_t, Show>& shows, float steps_a_second, uint64_t step, const OpenStream& open_stream);
    // The newest frame's size; nothing before the first.
    std::optional<Vec2> size(From from) const;
    // Which part of a stream's picture is at a point of the entity that shows it, in its own units: 0 to 1 on each side. Nothing before the first frame.
    std::optional<Vec2> part(Id stream, Vec2 at) const;
    // The most pictures a second of a program that anyone can see: what the iPads show, or less when code wrote so.
    float rate(Id program) const;
    process::PointerNews pointer(Id program) const;
    // Why a stream has no picture, or nothing.
    std::string failure(uint64_t stream) const;
    // What to report, each once.
    std::vector<std::string> problems();

    // The frames that came, and those that went into a picture.
    uint64_t came() const { return came_; }
    uint64_t taken() const { return taken_; }

private:
    using Clock = std::chrono::steady_clock;

    // A program's buffer as this GPU reads it, known by its file.
    struct Image {
        ino_t file = 0;
        render::DmaBuf buffer;
        render::DeviceHandle texture = render::kNoHandle;
        uint64_t used = 0;
    };
    // What frames come on: the compositor's channel, or one of a process under the hook.
    struct Connection {
        process::Fd channel;
        // The number of the newest frame on it.
        uint64_t newest = 0;
    };
    struct Source {
        // The hook's, on which every process that presents brings a connection of its own.
        process::Fd shared;
        std::vector<Connection> connections;
        std::optional<process::display::ReceivedFrame> newest;
        // Counts the frames of all programs, so no two have the same.
        uint64_t frame = 0;
        // The connection that waits for the newest one's buffer, or -1; whether a picture still wants it; and the sending that reads it.
        int owed = -1;
        bool wanted = false;
        uint64_t reads = 0;
        // What came that no compositor and no hook sends; its picture ends there.
        std::string broken;
        std::vector<Image> images;
        process::PointerNews pointer;
        // The pixels of a program that draws without a GPU, and which frame's they are.
        render::DeviceHandle uploaded = render::kNoHandle;
        uint32_t uploaded_width = 0, uploaded_height = 0;
        uint64_t uploaded_frame = 0;
    };
    struct Wanted {
        Show show;
        std::unique_ptr<Records> records;
    };
    struct Shown {
        Show show;
        std::unique_ptr<Picture> picture;
        // It shows nothing any more, and goes once its picture has ended.
        bool leaving = false;
        // The frame it has, and whether another waits for its turn or for room.
        uint64_t frame = 0;
        bool waits = false;
        // When the next one may go out, or one that failed is tried again.
        Clock::time_point turn{}, looked = Clock::now();
        // The time as the switching rule counts it, in steps; none passes while a frame waits.
        double steps = 0;
        std::string failed;
    };

    void run(std::stop_token stop);
    void hear();
    void open();
    void read(Source& from);
    bool read_message(Source& from, Connection& connection);
    void give_back(Source& from);
    void show(Shown& s);
    void take(Shown& s, Source& from, const Sending& how);
    render::DeviceHandle import(Source& from, std::string* why);
    render::DeviceHandle upload(Source& from, std::string* why);
    void forget(Source& from);
    void tell();
    void report(std::string problem);
    void wait() const;

    const std::string shaders_;
    const OpenGpu open_gpu_;
    process::Fd wake_;
    std::atomic<uint64_t> came_{0}, taken_{0}, step_{0};
    std::atomic<float> steps_a_second_{60};

    // For what more than one thread touches.
    mutable std::mutex mu_;
    std::vector<std::pair<From, process::Fd>> started_;
    std::map<uint64_t, Wanted> wanted_;
    std::map<From, Vec2> sizes_;
    std::map<From, process::PointerNews> pointers_;
    std::map<uint64_t, std::string> failures_;
    std::vector<std::string> problems_;

    // The media thread's own. The GPU is opened beside it, so no program waits for that.
    std::future<Gpu> opening_;
    std::optional<Gpu> gpu_;
    std::map<From, Source> sources_;
    std::map<uint64_t, Shown> shown_;

    std::jthread thread_;
};

} // namespace dv::stream
