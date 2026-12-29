// What a program's Vulkan hook takes, as a picture: a real Vulkan program on the machine's own GPU, which is lavapipe on CI.
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "davinci/process/hook.hpp"
#include "memory_picture.hpp"
#include "process/board_rig.hpp"
#include "process/vk_frames.hpp"
#include "src/stream/program_pictures.hpp"

using namespace dv;
using namespace dv::process::test;
using namespace std::chrono_literals;

namespace {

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

} // namespace

TEST_CASE("program pictures: what a program's Vulkan hook takes goes into a stream as a window's frames do, and every buffer comes back") {
    if (!can_export()) return;
    constexpr uint32_t kWidth = 64, kHeight = 48;
    constexpr uint64_t kStream = 1;
    Written written;
    stream::ProgramPictures pictures(DV_SHADERS_DIR);
    BoardRig b(test_world(0, size_t(1) << 30), Rig::settings(),
               [&](Id program, bool hook, process::Fd channel) { pictures.read({program, hook}, std::move(channel)); });
    process::LaunchSpec spec = b.shell("exec " DV_VK_PRESENT_PROBE " 600 16 336699", "hook.log");
    process::hook::add(spec, DV_VKHOOK_MANIFEST);
    const Id program = b.program(spec);
    const std::map<uint64_t, stream::ProgramPictures::Show> shows{{kStream, {.from = {program, true}, .min = {}, .max = {}, .seen = true, .settings = {.exact_rate = 60}}}};
    pictures.follow(shows, 60, 1, [&](Id) { return std::make_unique<ToWritten>(written); });

    REQUIRE_MESSAGE(b.until([&] {
        const std::lock_guard lock(written.mu);
        return !written.records.empty();
    }, 60s), (pictures.failure(kStream) + slurp(spec.log)));
    streamtest::MemoryPicture shown;
    surface::Follower follower(shown);
    {
        const std::lock_guard lock(written.mu);
        for (const auto& record : written.records) REQUIRE(follower.take(record));
    }
    REQUIRE_FALSE(shown.shown.empty());
    const auto& picture = shown.shown.back();
    CHECK((picture.head.surface.width == kWidth && picture.head.surface.height == kHeight));
    const std::vector<uint8_t> colour{0x33, 0x66, 0x99, 0xFF};
    for (size_t i = 0; i < picture.rgba.size(); i += colour.size()) REQUIRE(std::equal(colour.begin(), colour.end(), picture.rgba.begin() + ptrdiff_t(i)));
    // The hook sends no more than a ring of frames whose buffers it hasn't back.
    const uint64_t came = pictures.came();
    CHECK(b.until([&] { return pictures.came() > came + 3 * process::display::kMaxFramesInFlight; }));
    CHECK(pictures.failure(kStream) == "");
}
