// What a program's Vulkan hook takes, as a picture: a real Vulkan program on the machine's own GPU, which is lavapipe on CI.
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
#include "process/vk_frames.hpp"
#include "src/stream/program_pictures.hpp"
#include "stage.hpp"

using namespace dv;
using namespace dv::process::test;
using namespace std::chrono_literals;

namespace {

constexpr uint64_t kStream = 1;
constexpr size_t kStepsASecond = 60;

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

// A Vulkan program under the hook whose frames go into one stream, on a GPU that the validation layer watches where CI asks for it, with a stand-in for NVENC.
struct Hooked {
    FormatCheckedByImport filter;
    Written written;
    const render::Compiled shader = streamtest::compiled(DV_SHADERS_DIR, "surface");
    std::atomic<const render::VulkanDevice*> device{nullptr};
    stream::ProgramPictures pictures{DV_SHADERS_DIR, [this](const std::string&) { return open(); }};
    BoardRig b{test_world(0, size_t(1) << 30), Rig::settings(), [this](Id of, bool hook, process::Fd channel) { pictures.read({of, hook}, std::move(channel)); }};
    process::LaunchSpec spec;
    Id program;

    explicit Hooked(const std::string& script) : spec(b.shell(script, "hook.log")) {
        process::hook::add(spec, DV_VKHOOK_MANIFEST);
        program = b.program(spec);
    }
    stream::Gpu open() {
        stream::Gpu gpu;
        gpu.device = render::VulkanDevice::open({streamtest::env_on("DV_VULKAN_VALIDATION"), ""}, &gpu.why);
        if (!gpu.device) return gpu;
        gpu.passes = stream::Passes::make(*gpu.device, shader, &gpu.why);
        gpu.encoders = std::make_unique<streamtest::RawEncoders>();
        device = gpu.device.get();
        return gpu;
    }
    void follow(const PictureStream& settings, uint64_t step) {
        const std::map<uint64_t, stream::ProgramPictures::Show> shows{{kStream, {.from = {program, true}, .min = {}, .max = {}, .seen = true, .settings = settings}}};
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
    std::string why() { return pictures.failure(kStream) + slurp(spec.log); }
    void check_nothing_invalid() const {
        const render::VulkanDevice& d = *device.load();
        CHECK(d.validating() == streamtest::env_on("DV_VULKAN_VALIDATION"));
        CHECK_MESSAGE(d.validation_errors() == 0, d.first_validation_error());
    }
};

} // namespace

TEST_CASE("program pictures: what a program's Vulkan hook takes goes into a stream as a window's frames do, and every buffer comes back") {
    if (!can_export()) return;
    constexpr uint32_t kWidth = 64, kHeight = 48;
    Hooked h("exec " DV_VK_PRESENT_PROBE " 1200 16 336699");
    h.follow({.exact_rate = 60}, 1);

    REQUIRE_MESSAGE(h.b.until([&] { return h.records() > 0; }, 60s), h.why());
    streamtest::MemoryPicture shown;
    surface::Follower follower(shown);
    {
        const std::lock_guard lock(h.written.mu);
        for (const auto& record : h.written.records) REQUIRE(follower.take(record));
    }
    REQUIRE_FALSE(shown.shown.empty());
    const auto& picture = shown.shown.back();
    CHECK((picture.head.surface.width == kWidth && picture.head.surface.height == kHeight));
    const std::vector<uint8_t> colour{0x33, 0x66, 0x99, 0xFF};
    for (size_t i = 0; i < picture.rgba.size(); i += colour.size()) REQUIRE(std::equal(colour.begin(), colour.end(), picture.rgba.begin() + ptrdiff_t(i)));
    // The hook sends no more than a ring of frames whose buffers it hasn't back.
    const uint64_t came = h.pictures.came();
    CHECK(h.b.until([&] { return h.pictures.came() > came + 3 * process::display::kMaxFramesInFlight; }));
    CHECK(h.pictures.failure(kStream) == "");
    h.check_nothing_invalid();
}

TEST_CASE("program pictures: a program's video goes at the rate code wrote, also above the steps'") {
    if (!can_export()) return;
    Hooked h("exec " DV_VK_PRESENT_PROBE " 6000 4 336699+");
    const PictureStream settings{.encoder = true, .video_rate = 2 * kStepsASecond};
    uint64_t step = 1;
    h.follow(settings, step);
    REQUIRE_MESSAGE(h.b.until([&] { return h.video_pictures() > 0; }, 60s), h.why());

    const size_t before = h.video_pictures();
    constexpr size_t kSteps = 2 * kStepsASecond;
    for (size_t i = 0; i < kSteps; ++i) {
        h.follow(settings, ++step);
        std::this_thread::sleep_for(std::chrono::duration<double>(1.0 / kStepsASecond));
    }
    const size_t pictures = h.video_pictures() - before;
    MESSAGE(kSteps << " steps, " << pictures << " pictures of the video");
    CHECK(2 * pictures > 3 * kSteps);
    h.check_nothing_invalid();
}
