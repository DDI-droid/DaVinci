// Programs' frames as pictures: a real Vulkan program's on the machine's own GPU, which is lavapipe on CI, and frames that a test sends itself.
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "davinci/process/hook.hpp"
#include "memory_picture.hpp"
#include "process/board_rig.hpp"
#include "process/packets.hpp"
#include "process/vk_frames.hpp"
#include "src/stream/gpu_file.hpp"
#include "src/stream/program_pictures.hpp"
#include "stage.hpp"

using namespace dv;
using namespace dv::process::test;
using namespace std::chrono_literals;

namespace {

namespace display = process::display;

constexpr uint64_t kStream = 1;
constexpr size_t kStepsASecond = 60;
// The Vulkan program's window, and that of the frames a test sends.
constexpr uint32_t kWidth = 64, kHeight = 48;
constexpr uint32_t kColour = 0x336699, kOtherColour = 0xCC8844;

// Keeps every record, for a reader on another thread.
struct Written {
    std::mutex mu;
    std::vector<std::vector<std::byte>> records;
};

struct ToWritten final : dv::stream::Records {
    explicit ToWritten(Written& to) : written(to) {}
    bool put(std::vector<std::byte> record, uint64_t, bool) override {
        const std::lock_guard lock(written.mu);
        written.records.push_back(std::move(record));
        return true;
    }
    bool ready() const override { return true; }
    bool beginning_wanted() const override { return false; }
    std::vector<uint64_t> lost() override { return {}; }
    Written& written;
};

// Leaves out the layer's check of an imported buffer's format: it reads a list of modifiers that lavapipe doesn't fill in, and the import reads the older list that it does.
struct FormatCheckedByImport {
    FormatCheckedByImport() { setenv(kFilter, "VUID-VkImageViewCreateInfo-None-02273", 1); }
    ~FormatCheckedByImport() { unsetenv(kFilter); }
    static constexpr const char* kFilter = "VK_KHRONOS_VALIDATION_MESSAGE_ID_FILTER";
};

// One stream that shows a program, on a GPU that the validation layer watches where CI asks for it, with a stand-in for NVENC.
struct OneStream {
    FormatCheckedByImport filter;
    Written written;
    const render::Compiled shader = streamtest::compiled(DV_SHADERS_DIR, "surface");
    std::atomic<const render::VulkanDevice*> device{nullptr};
    stream::ProgramPictures::From from{Id(7), false};
    stream::ProgramPictures pictures{DV_SHADERS_DIR, [this](const std::string&) { return open(); }};

    stream::Gpu open() {
        stream::Gpu gpu;
        gpu.device = render::VulkanDevice::open({streamtest::env_on("DV_VULKAN_VALIDATION"), ""}, &gpu.why);
        if (!gpu.device) return gpu;
        gpu.passes = stream::Passes::make(*gpu.device, shader, &gpu.why);
        gpu.encoders = std::make_unique<streamtest::RawEncoders>();
        device = gpu.device.get();
        return gpu;
    }
    void follow(const PictureStream& settings, uint64_t step, float shown_at = 60) {
        const std::map<uint64_t, stream::ProgramPictures::Show> shows{{kStream, {.from = from, .min = {}, .max = {}, .seen = true, .settings = settings, .rate = shown_at}}};
        pictures.follow(shows, float(kStepsASecond), step, [this](Id) { return std::make_unique<ToWritten>(written); });
    }
    size_t records() {
        const std::lock_guard lock(written.mu);
        return written.records.size();
    }
    size_t video_pictures() {
        const std::lock_guard lock(written.mu);
        return size_t(std::count_if(written.records.begin(), written.records.end(), [](const auto& bytes) {
            const auto record = surface::read(bytes);
            return record && record->kind == surface::Kind::Video;
        }));
    }
    // The newest picture that an iPad would show.
    streamtest::MemoryPicture::Shown newest() {
        streamtest::MemoryPicture shown;
        surface::Follower follower(shown);
        const std::lock_guard lock(written.mu);
        for (const auto& record : written.records) REQUIRE(follower.take(record));
        REQUIRE_FALSE(shown.shown.empty());
        return shown.shown.back();
    }
    void check_nothing_invalid() const {
        const render::VulkanDevice& d = *device.load();
        CHECK(d.validating() == streamtest::env_on("DV_VULKAN_VALIDATION"));
        CHECK_MESSAGE(d.validation_errors() == 0, d.first_validation_error());
    }
};

// A Vulkan program under the hook.
struct Hooked : OneStream {
    BoardRig b{test_world(0, size_t(1) << 30), Rig::settings(), pictures.windows()};
    process::LaunchSpec spec;

    explicit Hooked(const std::string& script) : spec(b.shell(script, "hook.log")) {
        process::hook::add(spec, DV_VKHOOK_MANIFEST);
        from = {b.program(spec), true};
    }
    std::string why() { return pictures.failure(kStream) + slurp(spec.log); }
};

void paint(const process::Fd& buffer, uint32_t colour) {
    const std::vector<uint32_t> pixels(size_t(kWidth) * kHeight, colour);
    REQUIRE(::pwrite(buffer.get(), pixels.data(), pixels.size() * sizeof(uint32_t), 0) == ssize_t(pixels.size() * sizeof(uint32_t)));
}

display::Frame frame(uint64_t sequence) {
    display::Frame f;
    f.sequence = sequence;
    f.width = kWidth;
    f.height = kHeight;
    f.format = display::kFormats[0];
    f.planes = 1;
    f.strides[0] = kWidth * display::kBytesPerPixel;
    f.shared_memory = 1;
    return f;
}

// The test itself is the program's compositor, or what its hook's channel comes from.
struct Fed : OneStream {
    process::Fd program;

    explicit Fed(bool hook = false) {
        from.hook = hook;
        int ends[2];
        REQUIRE(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ends) == 0);
        program = process::Fd(ends[0]);
        pictures.read(from, process::Fd(ends[1]));
    }
    // A frame of one colour in shared memory; gives that memory.
    process::Fd send(uint64_t sequence, uint32_t colour) {
        process::Fd buffer(::memfd_create("dv-frame-test", MFD_CLOEXEC));
        paint(buffer, colour);
        const display::Frame f = frame(sequence);
        send_packet(program.get(), &f, sizeof(f), {buffer.get()});
        return buffer;
    }
    bool until(const std::function<bool()>& done, std::chrono::seconds limit = 20s) {
        const auto end = std::chrono::steady_clock::now() + limit;
        while (!done()) {
            if (std::chrono::steady_clock::now() > end) return false;
            std::this_thread::sleep_for(2ms);
        }
        return true;
    }
    bool given_back(uint64_t sequence) {
        display::FrameDone done;
        return until([&] { return ::recv(program.get(), &done, sizeof(done), MSG_DONTWAIT) == ssize_t(sizeof(done)) && done.sequence == sequence; });
    }
    bool says(const std::string& what) {
        return until([&] { return pictures.failure(kStream).find(what) != std::string::npos; });
    }
};

uint32_t first_colour(const streamtest::MemoryPicture::Shown& shown) { return uint32_t(shown.rgba[0]) << 16 | uint32_t(shown.rgba[1]) << 8 | shown.rgba[2]; }

} // namespace

TEST_CASE("program pictures: what a program's Vulkan hook takes goes into a stream as a window's frames do, and every buffer comes back") {
    if (!can_export()) return;
    Hooked h("exec " DV_VK_PRESENT_PROBE " 1200 16 336699");
    h.follow({.exact_rate = 60}, 1);

    REQUIRE_MESSAGE(h.b.until([&] { return h.records() > 0; }, 60s), h.why());
    const auto picture = h.newest();
    CHECK((picture.head.surface.width == kWidth && picture.head.surface.height == kHeight));
    const std::vector<uint8_t> colour{0x33, 0x66, 0x99, 0xFF};
    for (size_t i = 0; i < picture.rgba.size(); i += colour.size()) REQUIRE(std::equal(colour.begin(), colour.end(), picture.rgba.begin() + ptrdiff_t(i)));
    // The hook sends no more than a ring of frames whose buffers it hasn't back.
    const uint64_t came = h.pictures.came();
    CHECK(h.b.until([&] { return h.pictures.came() > came + 3 * process::display::kMaxFramesInFlight; }));
    CHECK(h.pictures.failure(kStream) == "");
    h.check_nothing_invalid();
}

TEST_CASE("program pictures: a program's video goes at the rate code wrote, or else at that of the display that shows it, also above the steps'") {
    if (!can_export()) return;
    Hooked h("exec " DV_VK_PRESENT_PROBE " 6000 4 336699+");
    PictureStream settings{.encoder = true};
    float shown_at = kStepsASecond;
    SUBCASE("code wrote one") { settings.video_rate = 2 * kStepsASecond; }
    SUBCASE("the display's") { shown_at = 2 * kStepsASecond; }
    uint64_t step = 1;
    h.follow(settings, step, shown_at);
    REQUIRE_MESSAGE(h.b.until([&] { return h.video_pictures() > 0; }, 60s), h.why());

    const size_t before = h.video_pictures();
    constexpr size_t kSteps = 2 * kStepsASecond;
    for (size_t i = 0; i < kSteps; ++i) {
        h.follow(settings, ++step, shown_at);
        std::this_thread::sleep_for(std::chrono::duration<double>(1.0 / kStepsASecond));
    }
    const size_t pictures = h.video_pictures() - before;
    MESSAGE(kSteps << " steps, " << pictures << " pictures of the video");
    CHECK(2 * pictures > 3 * kSteps);
    h.check_nothing_invalid();
}

TEST_CASE("program pictures: a window larger than video_side still goes as video, because its size is its display's") {
    if (!can_export()) return;
    Hooked h("exec " DV_VK_PRESENT_PROBE " 6000 16 336699+");
    h.follow({.encoder = true, .video_side = kWidth / 2}, 1);
    REQUIRE_MESSAGE(h.b.until([&] { return h.records() > 0; }, 60s), h.why());
    CHECK(h.b.until([&] { return h.video_pictures() > 0; }));
}

TEST_CASE("program pictures: a frame that took longer to draw doesn't replace a newer one that came before it") {
    if (!streamtest::device()) return;
    Fed f;
    f.send(2, kColour);
    f.send(1, kOtherColour);
    REQUIRE(f.given_back(1));
    f.follow({.exact_rate = 60}, 1);
    REQUIRE_MESSAGE(f.until([&] { return f.records() > 0; }), f.pictures.failure(kStream));
    CHECK(first_colour(f.newest()) == kColour);
}

TEST_CASE("program pictures: a window that stands still is taken again some time after it failed") {
    if (!streamtest::device()) return;
    Fed f;
    const process::Fd buffer = f.send(1, kColour);
    REQUIRE(f.given_back(1));
    REQUIRE(::ftruncate(buffer.get(), 0) == 0);
    f.follow({.exact_rate = 60}, 1);
    REQUIRE(f.says("its program's buffer is smaller than its picture"));
    paint(buffer, kColour);
    REQUIRE(f.until([&] { return f.records() > 0; }));
    CHECK(first_colour(f.newest()) == kColour);
    CHECK(f.until([&] { return f.pictures.failure(kStream).empty(); }));
}

TEST_CASE("program pictures: the GPU that makes them says its device file, and a software GPU says none") {
    std::string why;
    const auto device = render::VulkanDevice::open({}, &why);
    if (!device) return;
    const std::string file = dv::stream::gpu_file();
    MESSAGE(device->description() << ": '" << file << "'");
    if (device->description().find("llvmpipe") != std::string::npos) CHECK(file.empty());
    else CHECK((file.empty() || ::access(file.c_str(), R_OK | W_OK) == 0));
}

TEST_CASE("program pictures: a broken connect message of the hook ends its picture and says why") {
    if (!streamtest::device()) return;
    Fed f(true);
    f.follow({}, 1);
    send_packet(f.program.get(), "broken", sizeof("broken"), {});
    CHECK(f.says("not a connect message"));
}

TEST_CASE("program pictures: a buffer that this GPU can't read says why, and that its program likely draws on another GPU") {
    const process::Fd buffer = dmabuf();
    if (!buffer) return;
    constexpr uint64_t kIntelXTiled = uint64_t(1) << 56 | 1;
    Fed f;
    f.follow({.exact_rate = 60}, 1);
    display::Frame tiled = frame(1);
    tiled.shared_memory = 0;
    tiled.modifier = kIntelXTiled;
    send_packet(f.program.get(), &tiled, sizeof(tiled), {buffer.get()});
    CHECK_MESSAGE(f.says("it doesn't know how they are laid out, so the program likely draws on another GPU"), f.pictures.failure(kStream));
    CHECK(f.given_back(1));
}
