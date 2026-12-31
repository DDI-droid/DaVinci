// What a frame shows of a video: which picture, when, and what is decoded for it. The decoder here gives pictures that only know their time.
#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "assets.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/video_file.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/colour.hpp"
#include "davinci/render/description.hpp"
#include "davinci/render/video_player.hpp"
#include "davinci/save.hpp"
#include "scratch_dir.hpp"
#include "test_world.hpp"

using namespace dv;
using namespace dv::render;
using video::File;
using video::Video;

namespace {

using Bytes = std::vector<std::byte>;
using namespace std::chrono_literals;

constexpr uint32_t kIpad = 1u << uint32_t(RenderMethod::IPadNative);
constexpr ViewParams kView{{0, 0, 0}, 1, {800, 800}, 1};
constexpr double kNothing = -1;
constexpr const char *kH264 = "colours.mp4", *kHevc = "colours-hevc.mp4";
// Where that HEVC file has its second key picture, in the order of decoding.
constexpr size_t kSecondKey = 15;

Bytes media(const std::string& name) {
    Bytes out = read_test_file(("media/" + name).c_str());
    REQUIRE(!out.empty());
    return out;
}

File file_of(const char* name) {
    std::string problem;
    std::optional<File> file = video::read(media(name), problem);
    REQUIRE(file);
    return *std::move(file);
}

// Textures that only know from which second of a video they are shown, and how often its picture was halved.
class Textures final : public Device {
public:
    DeviceHandle of(double from, uint32_t halvings = 0) {
        shown_from[++made_] = from;
        halved[made_] = halvings;
        return made_;
    }
    std::map<DeviceHandle, double> shown_from;
    std::map<DeviceHandle, uint32_t> halved;

    uint32_t features() const override { return kAllFeatures; }
    Limits limits() const override { return {}; }
    Code code() const override { return Code::Msl; }
    bool clip_y_down() const override { return false; }
    uint64_t binding_alignment() const override { return 256; }
    DeviceHandle create_buffer(const BufferInfo&) override { return ++made_; }
    DeviceHandle create_texture(const TextureInfo&) override { return ++made_; }
    DeviceHandle create_sampler(const SamplerInfo&) override { return ++made_; }
    std::function<DeviceHandle()> compile_pipeline(const PipelineInfo&, std::string*) override { return {}; }
    void destroy(DeviceHandle h) override { shown_from.erase(h); }
    void write_buffer(DeviceHandle, uint64_t, std::span<const std::byte>) override {}
    void zero_buffer(DeviceHandle) override {}
    void copy_buffer(DeviceHandle, DeviceHandle, uint64_t, uint64_t) override {}
    void write_rows(DeviceHandle, uint32_t, std::span<const std::byte>) override {}
    void begin_render_pass(const RenderPassInfo&) override {}
    void end_render_pass() override {}
    void execute(const Call&) override {}
    bool submit(std::string*) override { return true; }
    bool read_texture(DeviceHandle, Bytes&) override { return false; }
    bool read_buffer(DeviceHandle, uint64_t, uint64_t, Bytes&) override { return false; }

private:
    DeviceHandle made_ = kNoHandle;
};

struct TimedPicture final : DecodedPicture {
    TimedPicture(double f, uint32_t h, std::atomic<int>& all) : from(f), halvings(h), in_memory(all) { ++in_memory; }
    ~TimedPicture() override { --in_memory; }
    DeviceHandle texture(Device& device) const override { return static_cast<Textures&>(device).of(from, halvings); }
    const double from;
    const uint32_t halvings;
    std::atomic<int>& in_memory;
};

// All the decoders of one iPad: what they were asked for, and what goes wrong with them.
struct Decoders {
    std::mutex m;
    std::condition_variable let_go;
    std::vector<size_t> decoded;
    int open = 0, opened = 0, most = INT_MAX;
    std::atomic<int> in_memory = 0;
    std::atomic<bool> decoding = false;
    // Pictures that can't be decoded, and how many fail whatever they are.
    std::set<size_t> broken;
    int fail = 0;
    // How many pictures may be begun.
    size_t may = SIZE_MAX;
    bool out_of_order = false;
    std::chrono::milliseconds takes{0};

    void hold(bool on) { let(on ? 0 : SIZE_MAX); }
    // Only so many pictures more are begun.
    void let(size_t more) {
        {
            const std::lock_guard lock(m);
            may = more == SIZE_MAX ? more : decoded.size() + more;
        }
        let_go.notify_all();
    }
    std::vector<size_t> so_far() {
        const std::lock_guard lock(m);
        return decoded;
    }
    bool begun(size_t picture) { return std::ranges::count(so_far(), picture) > 0; }
};

// Like VideoToolbox it refuses all that comes after a damaged picture, until the next key picture.
class TimedDecoder final : public PictureDecoder {
public:
    explicit TimedDecoder(Decoders& all) : all_(all) {}
    ~TimedDecoder() override { close(); }

    Opened open(const File& file, std::span<const std::byte>) override {
        close();
        file_ = &file;
        next_ = file.pictures.size();
        refuses_ = false;
        const std::lock_guard lock(all_.m);
        if (all_.open == all_.most) return Opened::TooMany;
        ++all_.open;
        ++all_.opened;
        open_ = true;
        return Opened::Yes;
    }
    std::shared_ptr<const DecodedPicture> decode(size_t picture, std::optional<uint32_t> halvings) override {
        all_.decoding = true;
        std::unique_lock lock(all_.m);
        all_.let_go.wait(lock, [&] { return all_.decoded.size() < all_.may; });
        all_.decoded.push_back(picture);
        const bool key = file_->pictures[picture].key, damaged = all_.broken.contains(picture);
        while (next_ < picture && all_.broken.contains(next_)) ++next_;
        all_.out_of_order |= picture != next_ && !key && !refuses_;
        next_ = picture + 1;
        refuses_ = damaged || (refuses_ && !key);
        const bool fails = refuses_ || (all_.fail && all_.fail--);
        const auto takes = all_.takes;
        lock.unlock();
        std::this_thread::sleep_for(takes);
        auto result = halvings && !fails ? std::make_shared<TimedPicture>(file_->pictures[picture].from, *halvings, all_.in_memory) : nullptr;
        all_.decoding = false;
        return result;
    }

private:
    void close() {
        if (!std::exchange(open_, false)) return;
        const std::lock_guard lock(all_.m);
        --all_.open;
    }
    Decoders& all_;
    const File* file_ = nullptr;
    size_t next_ = 0;
    bool open_ = false, refuses_ = false;
};

// An iPad's board, its scene and its player.
struct Pad {
    explicit Pad(std::unique_ptr<World> world = test_world(0, size_t(1) << 30)) : w(std::move(world)), lib(*w), root(lib.open()) {}
    ~Pad() {
        decoders.hold(false);
        CHECK_FALSE(decoders.out_of_order);
    }

    Id video(const Bytes& file, Vec3d at = {}) {
        const Id id = video::create(*w, file.data(), file.size(), Placement{at}, root);
        w->step();
        return id;
    }
    Id video(const char* name, Vec3d at = {}) { return video(media(name), at); }
    void step(int n = 1) {
        for (int i = 0; i < n; ++i) w->step();
    }
    void frame() {
        player.update(view);
        scene.update(kIpad);
    }
    // Frames until this holds, ten seconds at most.
    template <class Done> bool until(const Done& done) {
        const auto end = std::chrono::steady_clock::now() + 10s;
        for (frame(); !done(); frame()) {
            if (std::chrono::steady_clock::now() > end) return false;
            std::this_thread::sleep_for(200us);
        }
        return true;
    }
    void frames_for(std::chrono::milliseconds time) {
        const auto end = std::chrono::steady_clock::now() + time;
        until([&] { return std::chrono::steady_clock::now() > end; });
    }

    std::vector<Item> items(Id id) const {
        std::vector<Item> out;
        for (const Segment& s : scene.segments_of(id))
            for (uint32_t i = s.begin; i < s.end; ++i) out.push_back(scene.items()[scene.order()[i]]);
        return out;
    }
    bool plain(Id id) const {
        const std::vector<Item> all = items(id);
        const Vec4 grey = working_colour(kPlainLook);
        return all.size() == 1 && all[0].kind == uint32_t(ItemKind::Outline) && std::memcmp(&all[0].color, &grey, sizeof(grey)) == 0;
    }
    // From which second of its file the picture is that the scene draws.
    double shown(Id id) const {
        const NodePicture* picture = scene.picture(id);
        const auto known = picture ? device.shown_from.find(picture->texture) : device.shown_from.end();
        return known == device.shown_from.end() ? kNothing : known->second;
    }
    // How often it was halved; -1 for none.
    int halvings(Id id) const {
        const NodePicture* picture = scene.picture(id);
        const auto known = picture ? device.halved.find(picture->texture) : device.halved.end();
        return known == device.halved.end() ? -1 : int(known->second);
    }
    // And of the one that it should be.
    double due(Id id) { return due(id, double(w->board_step())); }
    double due(Id id, double step) {
        const PayloadBytes& bytes = *w->payloads().get(w->get<Video>(id)->source);
        std::string problem;
        const std::optional<File> file = video::read({bytes.data(), bytes.size()}, problem);
        REQUIRE(file);
        return file->pictures[file->shown_at(video::position(*w, id, step))].from;
    }
    bool shows_what_is_due(Id id) {
        const double wanted = due(id);
        const bool good = until([&] { return shown(id) == wanted; });
        INFO("at " << video::position(*w, id) << " s it shows the picture from " << shown(id) << " and not that from " << wanted);
        CHECK(good);
        return good;
    }
    std::string why(Id id) const {
        const RenderFailure* f = w->get<RenderFailure>(id);
        return f ? f->why : "";
    }

    ViewParams view = kView;
    std::unique_ptr<World> w;
    board::Library lib;
    Id root;
    GpuScene scene{*w, lib.order()};
    Textures device;
    Decoders decoders;
    VideoPlayer player{*w, device, scene, [this] { return std::make_unique<TimedDecoder>(decoders); }};
};

Bytes bytes_of(std::string_view text) {
    Bytes out(text.size());
    std::ranges::transform(text, out.begin(), [](char c) { return std::byte(c); });
    return out;
}

// A file with another number at a place in one of its boxes.
Bytes changed(Bytes file, std::string_view box, size_t at, uint32_t number) {
    const Bytes bytes = {std::byte(number >> 24), std::byte(number >> 16), std::byte(number >> 8), std::byte(number)};
    const auto found = std::ranges::search(file, bytes_of(box)).begin();
    REQUIRE(found != file.end());
    std::ranges::copy(bytes, found + std::ptrdiff_t(box.size() + at));
    return file;
}

// A second of 8000 by 8000 pixels, by what its file says.
Bytes huge() { return changed(media(kH264), "stsd", 40, 8000u << 16 | 8000u); }
// All its pictures build on the first.
Bytes one_key() { return changed(media(kH264), "stss", 4, 1); }
// Each of its pictures lasts so many seconds, and all are shown.
Bytes slides(uint32_t seconds) { return changed(changed(media(kH264), "stts", 12, seconds * 15360), "elst", 8, 0); }

} // namespace

TEST_CASE("video player: every step shows the picture whose time it is, and each picture is decoded once") {
    for (const char* name : {kH264, kHevc}) {
        INFO(name);
        Pad p;
        const Id id = p.video(name);
        video::play(*p.w, id, true);
        for (int i = 0; i < 59; ++i) {
            if (!p.shows_what_is_due(id)) return;
            p.step();
        }
        const std::vector<size_t> decoded = p.decoders.so_far();
        REQUIRE(decoded.size() == 30);
        for (size_t i = 0; i < decoded.size(); ++i) CHECK(decoded[i] == i);
    }
}

TEST_CASE("video player: until its first picture a video is a plain area as big as it, and the picture then lies there") {
    Pad p;
    p.decoders.hold(true);
    const Id under = p.video(kH264), id = p.video(kH264), over = p.video(kH264);
    p.frames_for(20ms);
    REQUIRE(p.plain(id));
    const Vec4 area = p.items(id)[0].rect;
    CHECK(area.x == doctest::Approx(0).epsilon(0.5));
    CHECK(area.z == doctest::Approx(320).epsilon(0.01));
    CHECK(area.w == doctest::Approx(180).epsilon(0.01));
    p.decoders.hold(false);
    REQUIRE(p.until([&] { return p.shown(under) == 0 && p.shown(id) == 0 && p.shown(over) == 0; }));
    REQUIRE(p.items(id).size() == 1);
    const Item picture = p.items(id)[0];
    CHECK(picture.kind == uint32_t(ItemKind::Image));
    CHECK(picture.rect.x == 0);
    CHECK(picture.rect.y == 0);
    CHECK(picture.rect.z == 320);
    CHECK(picture.rect.w == 180);
    const std::vector<Segment> drawn = p.scene.segments({});
    REQUIRE(drawn.size() == 3);
    CHECK(drawn[0].image == under);
    CHECK(drawn[1].image == id);
    CHECK(drawn[2].image == over);
}

TEST_CASE("video player: a paused video shows its picture and decodes nothing more") {
    Pad p;
    const Id id = p.video(kH264);
    video::play(*p.w, id, true);
    p.step(20);
    p.shows_what_is_due(id);
    video::play(*p.w, id, false);
    p.step(30);
    p.shows_what_is_due(id);
    const size_t decoded = p.decoders.so_far().size();
    p.frames_for(100ms);
    CHECK(p.decoders.so_far().size() == decoded);
    // Its decoder is closed soon, and the picture stays.
    CHECK(p.until([&] { return p.player.decoding() == 0; }));
    p.shows_what_is_due(id);
    video::play(*p.w, id, true);
    p.step(5);
    p.shows_what_is_due(id);
}

TEST_CASE("video player: a seek shows the picture asked for, forwards and back") {
    for (const char* name : {kH264, kHevc}) {
        INFO(name);
        Pad p;
        const Id id = p.video(name);
        for (const double to : {0.0, 0.9, 0.3, 0.55, 0.58, 0.5, 0.99, 1.0, 0.0}) {
            video::seek(*p.w, id, to);
            p.step();
            p.shows_what_is_due(id);
        }
    }
}

TEST_CASE("video player: a seek that takes long shows a key picture on its way, unless what is shown is nearer") {
    Pad p;
    const Id id = p.video(kH264);
    p.shows_what_is_due(id);
    // The key picture is there once the one after it has been begun.
    const auto seek_past_key = [&](double to) {
        const size_t before = p.decoders.so_far().size();
        p.decoders.let(2);
        video::seek(*p.w, id, to);
        p.step();
        REQUIRE(p.until([&] { return p.decoders.so_far().size() == before + 2; }));
        p.frame();
    };
    seek_past_key(0.91);
    CHECK(p.shown(id) == doctest::Approx(0.5));
    p.decoders.hold(false);
    p.shows_what_is_due(id);
    const double last = p.shown(id);
    // Decoded before the one that is shown, so the way there begins at the key picture again.
    seek_past_key(0.81);
    CHECK(p.shown(id) == last);
    p.decoders.hold(false);
    p.shows_what_is_due(id);
}

TEST_CASE("video player: a seek back during play shows at once, also where each picture lasts a second") {
    Pad p;
    const Id id = p.video(slides(1));
    video::play(*p.w, id, true);
    p.step(330);
    p.shows_what_is_due(id);
    video::seek(*p.w, id, 4.2);
    p.step();
    p.shows_what_is_due(id);
}

TEST_CASE("video player: at another rate each step shows the picture whose time it is") {
    for (const float rate : {0.5f, 2.f}) {
        INFO("rate " << rate);
        Pad p;
        const Id id = p.video(kH264);
        video::rate(*p.w, id, rate);
        video::play(*p.w, id, true);
        for (int i = 0; i < 40; ++i) {
            if (!p.shows_what_is_due(id)) return;
            p.step();
        }
    }
}

TEST_CASE("video player: a loop goes round without a gap") {
    for (const char* name : {kH264, kHevc}) {
        INFO(name);
        Pad p;
        const Id id = p.video(name);
        video::loop(*p.w, id, true);
        video::seek(*p.w, id, 0.8);
        video::play(*p.w, id, true);
        for (int i = 0; i < 90; ++i) {
            if (!p.shows_what_is_due(id)) return;
            p.step();
        }
    }
}

TEST_CASE("video player: a loop of three pictures goes round too") {
    Pad p;
    // Its table of sizes says that there are three.
    const Id id = p.video(changed(media(kH264), "stsz", 8, 3));
    video::loop(*p.w, id, true);
    video::play(*p.w, id, true);
    for (int i = 0; i < 20; ++i) {
        if (!p.shows_what_is_due(id)) return;
        p.step();
    }
}

TEST_CASE("video player: one that ends stays on its last picture") {
    Pad p;
    const Id id = p.video(kH264);
    video::play(*p.w, id, true);
    p.step(70);
    p.shows_what_is_due(id);
    CHECK(p.shown(id) == doctest::Approx(29.0 / 30));
    CHECK_FALSE(p.w->get<Video>(id)->playing);
}

TEST_CASE("video player: two iPads show the same moment of a video, also when one looks at it later") {
    Pad a, b;
    const Id on_a = a.video(kHevc), on_b = b.video(kHevc);
    video::play(*a.w, on_a, true);
    b.w->set(on_b, *a.w->get<Video>(on_a));
    for (int i = 0; i < 50; ++i) {
        a.step();
        b.step();
        if (!a.shows_what_is_due(on_a)) return;
        if (i < 20) continue;
        if (!b.shows_what_is_due(on_b)) return;
        CHECK(a.shown(on_a) == b.shown(on_b));
    }
}

TEST_CASE("video player: out of view it decodes nothing, and shows its last picture at once when it is seen again") {
    Pad p;
    const Id id = p.video(kH264, {5000, 0, 0});
    video::play(*p.w, id, true);
    p.step(10);
    p.frames_for(100ms);
    CHECK(p.decoders.so_far().empty());
    CHECK(p.player.decoding() == 0);
    const auto put = [&](double x) {
        p.w->set(id, Placement{{x, 0, 0}});
        p.step();
    };
    put(0);
    p.shows_what_is_due(id);
    CHECK(p.player.decoding() == 1);
    const double last = p.shown(id);
    put(5000);
    CHECK(p.until([&] { return p.player.decoding() == 0; }));
    const size_t decoded = p.decoders.so_far().size();
    p.step(20);
    p.frames_for(50ms);
    CHECK(p.decoders.so_far().size() == decoded);
    p.decoders.hold(true);
    put(0);
    p.frame();
    CHECK(p.shown(id) == last);
    p.decoders.hold(false);
    p.shows_what_is_due(id);
}

TEST_CASE("video player: of the videos out of view only the last pictures of some are kept") {
    Pad p;
    const Id small = p.video(kH264), big = p.video(huge());
    REQUIRE(p.until([&] { return p.shown(small) == 0 && p.shown(big) == 0; }));
    for (const Id id : {big, small}) {
        p.w->set(id, Placement{{20000, 0, 0}});
        p.step();
        p.frame();
        p.frame();
    }
    CHECK(p.shown(small) == 0);
    CHECK(p.shown(big) == kNothing);
    p.w->set(big, Placement{});
    p.step();
    CHECK(p.until([&] { return p.shown(big) == 0; }));
}

TEST_CASE("video player: no frame waits for a decoder that takes long, and keeps the last picture") {
    Pad p;
    const Id id = p.video(kH264);
    video::play(*p.w, id, true);
    p.shows_what_is_due(id);
    p.decoders.hold(true);
    // Those that were ahead are shown; then nothing newer comes.
    p.step(20);
    p.frames_for(20ms);
    const double last = p.shown(id);
    CHECK(last >= 0);
    CHECK(last < p.due(id));
    p.step(10);
    p.frame();
    CHECK(p.shown(id) == last);
    p.decoders.hold(false);
    p.shows_what_is_due(id);
}

TEST_CASE("video player: with a decoder that is slower than the video the picture still moves") {
    Pad p;
    const Id id = p.video(one_key());
    p.shows_what_is_due(id);
    p.decoders.takes = 50ms;
    p.decoders.hold(true);
    video::play(*p.w, id, true);
    double last = p.shown(id);
    int since = 0, most = 0;
    // One and a half pictures are due for each that is decoded.
    for (int i = 0; i < 18; ++i) {
        const size_t before = p.decoders.so_far().size();
        p.decoders.let(1);
        REQUIRE(p.until([&] { return p.decoders.so_far().size() > before; }));
        const double shown = p.shown(id);
        CHECK(shown >= last);
        since = shown == std::exchange(last, shown) ? since + 1 : 0;
        most = std::max(most, since);
        p.step(3);
    }
    INFO(most << " pictures were decoded and none of them shown");
    CHECK(most < 6);
}

TEST_CASE("video player: one whose pictures stay for long keeps its decoder while it plays") {
    Pad p;
    const Id id = p.video(slides(5));
    video::play(*p.w, id, true);
    p.shows_what_is_due(id);
    p.frames_for(3500ms);
    CHECK(p.player.decoding() == 1);
    const std::lock_guard lock(p.decoders.m);
    CHECK(p.decoders.opened == 1);
}

TEST_CASE("video player: the clock that frames show never goes back for a step that came late, and no picture is decoded again") {
    Pad p;
    const Id id = p.video(kH264);
    p.shows_what_is_due(id);
    video::play(*p.w, id, true);
    double time = 0, last = 0;
    for (int i = 0; i < 70; ++i) {
        // Two of nine frames have no step.
        if (i % 9 < 7) p.step();
        p.scene.show_at(1000 + i / 60.0);
        CHECK(p.scene.shown_time() >= std::exchange(time, p.scene.shown_time()));
        const double wanted = p.due(id, time);
        REQUIRE(p.until([&] { return p.shown(id) >= wanted; }));
        CHECK(p.shown(id) >= std::exchange(last, p.shown(id)));
    }
    std::vector<size_t> decoded = p.decoders.so_far();
    std::ranges::sort(decoded);
    CHECK(std::ranges::adjacent_find(decoded) == decoded.end());
}

TEST_CASE("video player: one that comes late goes on from the next key picture that is due") {
    Pad p;
    const Id id = p.video(kHevc);
    p.decoders.hold(true);
    video::play(*p.w, id, true);
    p.frames_for(20ms);
    p.step(42);
    p.frame();
    p.decoders.hold(false);
    p.shows_what_is_due(id);
    for (const size_t picture : p.decoders.so_far()) CHECK((picture == 0 || picture >= kSecondKey));
}

TEST_CASE("video player: a video too many says so and stays plain, those that play go on, and its turn comes when one stops") {
    Pad p;
    p.decoders.most = 1;
    const Id first = p.video(kH264);
    video::loop(*p.w, first, true);
    video::play(*p.w, first, true);
    p.shows_what_is_due(first);
    const Id second = p.video(kH264);
    REQUIRE(p.until([&] { return !p.why(second).empty(); }));
    CHECK(p.why(second).starts_with("its file waits, as this iPad decodes no more videos at once"));
    CHECK(p.plain(second));
    p.step(10);
    p.shows_what_is_due(first);
    CHECK(p.why(first).empty());
    CHECK(p.player.decoding() == 1);
    p.w->destroy(first);
    CHECK(p.until([&] { return p.shown(second) == 0; }));
    p.frame();
    CHECK(p.why(second).empty());
}

TEST_CASE("video player: after rest one that waited for a decoder plays when one is free, and a broken file keeps its reason") {
    Pad p;
    p.decoders.most = 1;
    const Id first = p.video(kH264);
    video::loop(*p.w, first, true);
    video::play(*p.w, first, true);
    REQUIRE(p.shows_what_is_due(first));
    const Id second = p.video(kH264);
    REQUIRE(p.until([&] { return p.why(second).starts_with("its file waits, as this iPad decodes no more videos at once"); }));
    const Id broken = p.video(bytes_of("no video"));
    const std::string problem = p.why(broken);
    REQUIRE(problem.starts_with("its file is no MP4 or MOV file"));
    p.player.rest();
    CHECK(p.why(second).empty());
    CHECK(p.why(broken) == problem);
    p.w->destroy(first);
    CHECK(p.until([&] { return p.shown(second) == 0; }));
    CHECK(p.why(second).empty());
    CHECK(p.why(broken) == problem);
}

TEST_CASE("video player: one too many keeps the picture it had, and plays once it can, also if that picture was let go out of view") {
    Pad p;
    p.decoders.most = 1;
    const Id first = p.video(huge());
    p.shows_what_is_due(first);
    REQUIRE(p.until([&] { return p.player.decoding() == 0; }));
    const Id second = p.video(kH264);
    video::loop(*p.w, second, true);
    video::play(*p.w, second, true);
    p.shows_what_is_due(second);
    video::play(*p.w, first, true);
    p.step(10);
    REQUIRE(p.until([&] { return !p.why(first).empty(); }));
    CHECK(p.why(first).starts_with("its file waits, as this iPad decodes no more videos at once"));
    CHECK(p.shown(first) == 0);
    p.w->set(first, Placement{{50000, 0, 0}});
    p.step();
    p.frame();
    p.frame();
    CHECK(p.shown(first) == kNothing);
    CHECK(p.why(first).empty());
    p.w->destroy(second);
    p.w->set(first, Placement{});
    p.step();
    p.shows_what_is_due(first);
    CHECK(p.why(first).empty());
}

TEST_CASE("video player: a board that opens again says of a video why it can't play, until it has a file that can") {
    ScratchDir dir;
    Id id;
    {
        Pad p;
        save::Saver saver(*p.w, dir.path, 1);
        id = p.video(bytes_of("no video"));
        REQUIRE(p.why(id).starts_with("its file is no MP4 or MOV file"));
        saver.flush();
    }
    save::Loaded loaded = save::load(dir.path, size_t(1) << 30);
    REQUIRE(loaded.world);
    loaded.world->payloads().backing = save::payload_reader(dir.path);
    Pad p(std::move(loaded.world));
    p.step();
    CHECK(p.why(id).empty());
    CHECK(p.until([&] {
        p.step();
        return !p.why(id).empty();
    }));
    CHECK(p.why(id).starts_with("its file is no MP4 or MOV file"));
    CHECK(p.plain(id));
    const Bytes good = media(kH264);
    p.w->write<Video>(id)->source = p.w->payloads().put(good.data(), good.size(), p.w->step_number());
    p.step();
    CHECK(p.until([&] { return p.shown(id) == 0; }));
    p.frame();
    CHECK(p.why(id).empty());
}

TEST_CASE("video player: a picture that can't be decoded is left out, and a file with none that can says so") {
    Pad p;
    const File file = file_of(kH264);
    p.decoders.broken = {file.in_time[7]};
    const Id id = p.video(kH264);
    video::seek(*p.w, id, 7.0 / 30);
    p.step();
    p.frames_for(50ms);
    CHECK(p.shown(id) < 7.0 / 30);
    // Twice at most from the key picture on, of which there is one in fifteen.
    REQUIRE(p.decoders.so_far().size() <= 30);
    // Also once its thread has ended.
    p.frames_for(3500ms);
    CHECK(p.decoders.so_far().size() <= 30);
    video::seek(*p.w, id, 0.3);
    p.step();
    p.shows_what_is_due(id);
    CHECK(p.why(id).empty());

    Pad none;
    for (size_t i = 0; i < file.pictures.size(); ++i) none.decoders.broken.insert(i);
    const Id bad = none.video(kH264);
    REQUIRE(none.until([&] { return !none.why(bad).empty(); }));
    CHECK(none.why(bad).starts_with("its file holds pictures that this iPad can't decode"));
    CHECK(none.plain(bad));
    const size_t tried = none.decoders.so_far().size();
    none.frames_for(50ms);
    CHECK(none.decoders.so_far().size() == tried);
}

TEST_CASE("video player: a video that is shown small is halved as often, as photos are, and none changes back and forth between two sizes") {
    Pad p;
    const Id id = p.video(kH264);
    p.shows_what_is_due(id);
    CHECK(p.halvings(id) == 0);
    const auto at_zoom = [&](float zoom, int halvings) {
        INFO("at zoom " << zoom);
        p.view.zoom = zoom;
        CHECK(p.until([&] { return p.halvings(id) == halvings; }));
        CHECK(p.shown(id) == p.due(id));
    };
    const auto keeps_at_zoom = [&](float zoom, int halvings) {
        INFO("at zoom " << zoom);
        p.view.zoom = zoom;
        const size_t before = p.decoders.so_far().size();
        p.frames_for(20ms);
        CHECK(p.halvings(id) == halvings);
        CHECK(p.decoders.so_far().size() == before);
    };
    keeps_at_zoom(0.4f, 0);
    at_zoom(0.24f, 2);
    keeps_at_zoom(0.1f, 2);
    at_zoom(0.08f, 3);
    keeps_at_zoom(0.12f, 3);
    at_zoom(0.3f, 1);
    at_zoom(2, 0);
    p.w->set(id, Placement{.scale = {0.25f, 0.25f, 1}});
    p.step();
    at_zoom(1, 2);
}

TEST_CASE("video player: while it plays a video changes its size with the next pictures, and decodes none for it unless one stays for long") {
    Pad p;
    const Id id = p.video(kH264);
    video::play(*p.w, id, true);
    p.shows_what_is_due(id);
    p.view.zoom = 0.24f;
    for (int i = 0; i < 20; ++i) {
        p.step();
        if (!p.shows_what_is_due(id)) return;
    }
    CHECK(p.halvings(id) == 2);
    std::vector<size_t> decoded = p.decoders.so_far();
    std::ranges::sort(decoded);
    CHECK(std::ranges::adjacent_find(decoded) == decoded.end());

    Pad stays;
    const Id slide = stays.video(slides(1));
    video::play(*stays.w, slide, true);
    stays.shows_what_is_due(slide);
    stays.view.zoom = 0.24f;
    CHECK(stays.until([&] { return stays.halvings(slide) == 2; }));
    CHECK(stays.shown(slide) == stays.due(slide));
}

TEST_CASE("video player: a damaged picture takes none of those around it with it while the video plays") {
    Pad p;
    const File file = file_of(kH264);
    const size_t damaged = file.in_time[7];
    p.decoders.broken = {damaged};
    const Id id = p.video(kH264);
    video::play(*p.w, id, true);
    for (int i = 0; i < 59; ++i) {
        // The one after it is begun once it is given up, for which a slow machine may need longer than the board's step.
        const bool is_damaged = p.due(id) == file.pictures[damaged].from;
        if (is_damaged) REQUIRE(p.until([&] { return p.decoders.begun(file.in_time[8]); }));
        if (!is_damaged && !p.shows_what_is_due(id)) return;
        p.step();
    }
    CHECK(p.why(id).empty());
}

TEST_CASE("video player: a damaged key picture is never left out, as a decoder begins with it, and the video goes on with the next one") {
    Pad p;
    const File file = file_of(kH264);
    const size_t damaged = file.in_time[15];
    REQUIRE(file.pictures[damaged].key);
    p.decoders.broken = {damaged};
    const Id id = p.video(kH264);
    video::loop(*p.w, id, true);
    video::play(*p.w, id, true);
    p.step(28);
    p.shows_what_is_due(id);
    REQUIRE(p.until([&] { return p.decoders.begun(file.in_time[16]); }));
    p.step(32);
    p.shows_what_is_due(id);
    CHECK(p.why(id).empty());
}

TEST_CASE("video player: while the app is away, only the picture on show and the one before it stay in memory") {
    Pad p;
    const Id id = p.video(kH264);
    video::play(*p.w, id, true);
    p.step(10);
    p.shows_what_is_due(id);
    REQUIRE(p.until([&] { return p.decoders.in_memory >= 4; }));
    p.decoders.hold(true);
    p.step(10);
    REQUIRE(p.until([&] { return p.decoders.decoding.load(); }));
    p.player.rest();
    p.decoders.hold(false);
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    bool closed = false;
    while (std::chrono::steady_clock::now() < deadline) {
        {
            const std::lock_guard lock(p.decoders.m);
            closed = p.decoders.open == 0;
        }
        if (closed && p.decoders.in_memory <= 2) break;
        std::this_thread::sleep_for(200us);
    }
    CHECK(closed);
    CHECK(p.decoders.in_memory <= 2);
    CHECK(p.why(id).empty());
    p.step(10);
    p.shows_what_is_due(id);
    CHECK(p.why(id).empty());
}

TEST_CASE("video player: one that lost its decoder while the app was away goes on with another") {
    Pad p;
    const Id id = p.video(kH264);
    video::play(*p.w, id, true);
    p.step(10);
    p.shows_what_is_due(id);
    p.player.rest();
    {
        const std::lock_guard lock(p.decoders.m);
        p.decoders.fail = 1;
        p.decoders.out_of_order = false;
    }
    p.step(10);
    p.shows_what_is_due(id);
    CHECK(p.why(id).empty());
}

TEST_CASE("video player: a video that a node is told to draw goes on here until the node has a picture of it, and comes back") {
    Pad p;
    const Id id = p.video(kH264);
    const RenderFailure of_the_node{0, "it is a video, and the main node decodes none yet"};
    p.w->set(id, RenderOn{RenderMethod::NodeEncode});
    p.w->set(id, of_the_node);
    video::play(*p.w, id, true);
    p.step(10);
    p.shows_what_is_due(id);
    CHECK(p.why(id) == of_the_node.why);
    const DeviceHandle from_node = p.device.of(77);
    p.scene.show_picture(id, {from_node, {}});
    p.step(5);
    p.frames_for(20ms);
    CHECK(p.shown(id) == 77);
    CHECK(p.player.decoding() == 0);
    p.w->set(id, RenderOn{RenderMethod::IPadNative});
    p.step();
    p.shows_what_is_due(id);
    p.w->set(id, RenderOn{RenderMethod::None});
    p.step();
    p.frame();
    p.frame();
    CHECK(p.items(id).empty());
    CHECK(p.player.decoding() == 0);
}

TEST_CASE("video player: a video with a shader of an agent's own is left to that") {
    Pad p;
    const Id id = p.video(kH264);
    p.w->set(id, RenderDescription{Hash128{5, 6}});
    p.step();
    p.frames_for(20ms);
    CHECK(p.decoders.so_far().empty());
    CHECK_FALSE(p.scene.picture(id));
}

TEST_CASE("video player: the time that frames show goes on evenly between the steps, one to two behind them, and stands where a change was made") {
    Pad p;
    const Id id = p.video(kH264);
    CHECK(p.scene.shown_time() == double(p.w->board_step()));
    // Two frames for each step, as on a display with 120 a second.
    double before = 0;
    for (int i = 0; i < 40; ++i) {
        if (i % 2 == 0) p.step();
        p.scene.show_at(1000 + i / 120.0);
        const double now = p.scene.shown_time();
        if (i > 4) CHECK(now - before == doctest::Approx(0.5).epsilon(0.15));
        CHECK(now <= double(p.w->board_step()));
        CHECK(now >= double(p.w->board_step()) - 2);
        before = now;
    }
    video::seek(*p.w, id, 0.4);
    video::play(*p.w, id, true);
    const double made = double(p.w->board_step());
    CHECK(video::position(*p.w, id, made - 1.5) == doctest::Approx(0.4));
    CHECK(video::position(*p.w, id, made + 1.5) == doctest::Approx(0.425));
}
