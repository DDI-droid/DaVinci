#include "stage.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>

#include "davinci/net/streams.hpp"
#include "slow_files.hpp"
#include "test_world.hpp"

namespace streamtest {

using namespace dv;
using namespace dv::render;

namespace {

// Pictures a stand-in keeps to build on, as NVENC does, and those its decoder keeps.
constexpr size_t kReferences = 4, kDecoded = 16;
constexpr std::chrono::seconds kPatience{60};

std::unique_ptr<TestDevice> open_device() {
    std::string error;
    const bool validate = env_on("DV_VULKAN_VALIDATION"), required = env_on("DV_REQUIRE_GPU");
    std::unique_ptr<VulkanDevice> d = VulkanDevice::open({validate, ""}, &error);
    if (d) MESSAGE("Vulkan device: " << d->description() << std::string(d->validating() ? ", validating" : ", not validating"));
    else if (required) FAIL("no Vulkan device: " << error);
    else MESSAGE("picture tests skipped: " << error);
    if (d && validate && !d->validating()) FAIL("validation asked for, but the Khronos validation layer is not installed");
    return d ? std::make_unique<TestDevice>(std::move(*d)) : nullptr;
}

Resource world_resource(std::string name, Kind kind, Source source, std::string type = {}) {
    Resource r;
    r.name = std::move(name);
    r.kind = kind;
    r.origin = Origin::World;
    r.world.source = source;
    r.world.type = std::move(type);
    return r;
}

Description spot_description(Hash128 shader, const std::string& fragment) {
    Description d;
    d.resources = {world_resource("target", Kind::Texture, Source::Target), world_resource("view", Kind::Buffer, Source::View),
                   world_resource("entity", Kind::Buffer, Source::Element), world_resource("spot", Kind::Buffer, Source::Component, "streamtest::Spot")};
    Pipeline p;
    p.shader = shader;
    p.vertex = "spot_vertex";
    p.fragment = fragment;
    p.topology = Topology::TriangleStrip;
    d.pipelines = {p};
    Command draw;
    draw.pipeline = 0;
    draw.binds = {{"view", 1}, {"entity", 2}, {"spot", 3}};
    draw.count[0] = Count::of(4);
    Pass pass;
    pass.name = "spot";
    pass.color = {{0, Load::Keep, {}}};
    pass.commands = {draw};
    d.passes = {pass};
    return d;
}

class Port final : public stream::Records {
public:
    explicit Port(std::shared_ptr<Stream> s) : stream_(std::move(s)) {}
    bool put(std::vector<std::byte> record, uint64_t step, bool begins) override {
        if (!stream_->room) return false;
        stream_->taking = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(stream_->takes_ms));
        stream_->taking = false;
        std::lock_guard g(stream_->mu);
        if (begins) stream_->wanted = false;
        stream_->puts.push_back({std::move(record), step, begins, Clock::now()});
        return true;
    }
    bool ready() const override { return stream_->room; }
    bool beginning_wanted() const override { return stream_->wanted; }
    std::vector<uint64_t> lost() override {
        std::lock_guard g(stream_->mu);
        return std::exchange(stream_->lost, {});
    }

private:
    std::shared_ptr<Stream> stream_;
};

struct RawInput final : stream::EncoderInput {
    const std::byte* bytes = nullptr;
};

void difference(std::vector<uint8_t>& to, const std::vector<uint8_t>& from) {
    for (size_t i = 0; i < to.size(); ++i) to[i] ^= from[i];
}

class RawSession final : public stream::VideoEncoder {
public:
    RawSession(RawEncoders& of, const stream::VideoFormat& format, std::span<const std::unique_ptr<stream::EncoderInput>> inputs)
        : of_(of), format_(format) {
        for (const auto& i : inputs) inputs_.push_back(static_cast<const RawInput&>(*i).bytes);
        ++of_.sessions;
        ++of_.opened;
    }
    ~RawSession() override { --of_.sessions; }

    std::optional<stream::EncodedPicture> encode(uint32_t input, uint32_t number, bool from_nothing) override {
        for (const uint64_t begun = of_.steps; of_.steps < begun + of_.takes_steps;) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (of_.fails) return std::nullopt;
        const size_t row = size_t(format_.width) * surface::kPixelBytes;
        std::vector<uint8_t> picture(row * format_.height);
        for (uint32_t y = 0; y < format_.height; ++y) std::memcpy(picture.data() + y * row, inputs_[input] + size_t(y) * format_.stride, row);
        std::vector<uint8_t> sent = picture;
        if (from_nothing) kept_.clear();
        stream::EncodedPicture out;
        if (!kept_.empty()) {
            out.after = kept_.back().first;
            difference(sent, kept_.back().second);
        }
        kept_.emplace_back(number, std::move(picture));
        if (kept_.size() > kReferences) kept_.pop_front();
        const uint32_t size[] = {format_.width, format_.height};
        out.hevc.resize(sizeof(size));
        std::memcpy(out.hevc.data(), size, sizeof(size));
        surface::pack(sent.data(), row, format_.width, format_.height, out.hevc);
        return out;
    }
    void lost(uint32_t number) override {
        std::erase_if(kept_, [&](const auto& k) { return k.first >= number; });
    }

private:
    RawEncoders& of_;
    stream::VideoFormat format_;
    std::vector<const std::byte*> inputs_;
    std::deque<std::pair<uint32_t, std::vector<uint8_t>>> kept_;
};

} // namespace

bool env_on(const char* name) {
    const char* v = std::getenv(name);
    return v && *v && std::string(v) != "0";
}

std::function<DeviceHandle()> TestDevice::compile_pipeline(const PipelineInfo& info, std::string* error) {
    ++asked;
    asked_by_the_steps += std::this_thread::get_id() == steps_;
    std::this_thread::sleep_for(std::chrono::milliseconds(compiling_ms));
    return VulkanDevice::compile_pipeline(info, error);
}

TestDevice* device() {
    static const std::unique_ptr<TestDevice> d = open_device();
    return d.get();
}

std::string problems() {
    const VulkanDevice* d = device();
    if (!d || !d->validation_errors()) return {};
    return std::to_string(d->validation_errors()) + " validation errors, the first: " + d->first_validation_error();
}

// Compiled once for the run, as the node compiles its shaders when it starts.
Compiled compiled(const std::string& directory, const std::string& name) {
    static SlangCompiler compiler({DV_SHADERS_DIR, DV_HARFBUZZ_DIR});
    static std::map<std::string, Compiled> done;
    if (const auto it = done.find(name); it != done.end()) return it->second;
    std::ifstream file(directory + "/" + name + ".slang");
    std::stringstream source;
    source << file.rdbuf();
    std::string error;
    std::optional<Compiled> c = compiler.compile(name, source.str(), &error);
    REQUIRE_MESSAGE(c, error);
    return done.emplace(name, std::move(*c)).first->second;
}

const Raw* RawDecoder::operator()(const surface::Video& v) {
    uint32_t size[2] = {};
    std::memcpy(size, v.hevc.data(), sizeof(size));
    Raw raw{size[0], size[1], std::vector<uint8_t>(size_t(size[0]) * size[1] * surface::kPixelBytes)};
    REQUIRE(surface::unpack(v.hevc.subspan(sizeof(size)), raw.width, raw.height, raw.rgba.data(), size_t(raw.width) * surface::kPixelBytes));
    if (v.after) difference(raw.rgba, pictures_.at(v.after).rgba);
    if (pictures_.size() == kDecoded) pictures_.erase(pictures_.begin());
    return &(pictures_[v.number] = std::move(raw));
}

Follower::Follower(Decode decode) : decode_(std::move(decode)) {}

bool Follower::exact() const {
    return !shown_.squares.empty() && std::all_of(shown_.squares.begin(), shown_.squares.end(), [](Has h) { return h == Has::Exact; });
}

void Follower::skip(Stream& s) {
    std::lock_guard g(s.mu);
    at_ = s.puts.size();
}

void Follower::join(Stream& s) {
    skip(s);
    joins_ = true;
    s.wanted = true;
}

void Follower::follow(Stream& s, uint64_t step) {
    std::lock_guard g(s.mu);
    for (; at_ < s.puts.size() && s.puts[at_].step <= step; ++at_) {
        joins_ = joins_ && !s.puts[at_].begins;
        if (joins_) continue;
        if (to_lose_) --to_lose_;
        else take(s.puts[at_].bytes);
    }
}

void Follower::take(std::span<const std::byte> bytes) {
    const std::optional<surface::Record> r = surface::read(bytes);
    REQUIRE(r);
    if (!place_.take(*r)) {
        ++unusable_;
        return;
    }
    // Nothing more comes of an earlier step.
    if (r->head.step > step_) show();
    step_ = r->head.step;
    whole_ = r->head.whole;
    const surface::Surface& s = r->head.surface;
    const size_t stride = size_t(s.width) * surface::kPixelBytes;
    if (s.number != next_.surface.number || next_.rgba.empty())
        next_ = {s, std::vector<uint8_t>(stride * s.height), std::vector<Has>(surface::square_count(s.width, s.height), Has::Nothing)};
    next_.surface = s;
    const auto pixels_of = [&](const surface::Area& a) { return next_.rgba.data() + a.y * stride + size_t(a.x) * surface::kPixelBytes; };
    for (const surface::Square& q : r->squares) {
        const surface::Area a = surface::square_area(s.width, s.height, q.index);
        REQUIRE(surface::unpack(q.packed, a.width, a.height, pixels_of(a), stride));
        next_.squares[q.index] = Has::Exact;
    }
    if (r->kind == surface::Kind::Video) {
        const Raw* video = decode_(r->video);
        REQUIRE(video);
        for (uint32_t i : r->video.squares) {
            const surface::Area a = surface::square_area(s.width, s.height, i);
            for (uint32_t y = 0; y < a.height; ++y)
                std::memcpy(pixels_of(a) + y * stride, video->rgba.data() + ((size_t(a.y) + y) * video->width + a.x) * surface::kPixelBytes,
                            size_t(a.width) * surface::kPixelBytes);
            next_.squares[i] = Has::Video;
        }
    }
    if (r->head.last) show();
}

void Follower::show() {
    if (whole_) shown_ = next_;
}

std::unique_ptr<stream::EncoderInput> RawEncoders::make_input(VulkanDevice& device, uint64_t bytes) {
    const std::optional<ReadBack> memory = shares ? device.create_read_back(bytes) : std::nullopt;
    if (!memory) return nullptr;
    auto input = std::make_unique<RawInput>();
    input->buffer = memory->buffer;
    input->bytes = memory->bytes;
    return input;
}

std::unique_ptr<stream::VideoEncoder> RawEncoders::open(const stream::VideoFormat& format,
                                                        std::span<const std::unique_ptr<stream::EncoderInput>> inputs, std::string* why) {
    if (sessions >= most) {
        *why = "every session is taken";
        return nullptr;
    }
    alpha = format.alpha;
    bits = format.bits_per_second;
    return std::make_unique<RawSession>(*this, format, inputs);
}

Stage::Stage(stream::Encoders* encoders, Vec2 screen) : w(test_world(0, size_t(1) << 30)) {
    w->on_error = [this](const std::string& e) { reports.push_back(e); };
    lib.open();
    view = w->create(lib.root());
    look_at({});
    const Id display = w->create(lib.root());
    Screen s;
    s.size = screen;
    w->set(display, s);
    w->set(display, ScreenView{view});
    Compiled compiled_spot = compiled(DV_STREAM_TESTS_DIR, "spot");
    const Hash128 shader = store(*w, compiled_spot);
    patterned = put(*w, spot_description(shader, "spot_fragment"));
    flat = put(*w, spot_description(shader, "flat_fragment"));
    Compiled cull = compiled(DV_SHADERS_DIR, "scene_cull"), draw = compiled(DV_SHADERS_DIR, "scene");
    stream::PicturesConfig config;
    config.device = device();
    config.encoders = encoders;
    std::string why;
    config.passes = stream::Passes::make(*device(), compiled(DV_SHADERS_DIR, "surface"), &why);
    REQUIRE_MESSAGE(config.passes, why);
    config.scene_cull = store(*w, cull);
    config.scene_draw = store(*w, draw);
    config.open_stream = [this](World&, Id id) {
        std::shared_ptr<Stream>& s = streams_[id.v];
        s = std::make_shared<Stream>();
        return std::make_unique<Port>(s);
    };
    pictures = std::make_unique<stream::Pictures>(*w, lib.order(), std::move(config));
    library_system(*w, "dv.render", [this](World&) { pictures->render(); });
}

Stage::~Stage() {
    w->remove_system("dv.render");
    pictures.reset();
    CHECK(problems() == "");
    for (const std::string& r : reports) FAIL_CHECK("reported: " << r);
}

Id Stage::spot(Vec3d at, Vec2 size, const Spot& look) {
    const Id id = w->create(lib.root());
    Placement p;
    p.pos = at;
    w->set(id, p);
    w->set(id, Bounds{{-size.x / 2, -size.y / 2, 0}, {size.x / 2, size.y / 2, 0}});
    w->set(id, look);
    w->set(id, RenderDescription{patterned});
    draw_on_node(id);
    return id;
}

void Stage::draw_on_node(Id id) {
    const Id stream = w->create(lib.root());
    w->set(stream, StreamSource{});
    w->set(id, StreamSink{stream});
    w->set(id, RenderOn{RenderMethod::NodeEncode});
}

void Stage::look_at(Vec3d camera, float zoom) {
    ViewState v;
    v.camera = camera;
    v.zoom = zoom;
    w->set(view, v);
}

bool Stage::busy() {
    return std::any_of(streams_.begin(), streams_.end(), [&](const auto& s) {
        const stream::Picture* p = pictures->picture(Id(s.first));
        return p && !p->idle();
    });
}

void Stage::step(int count) {
    for (int i = 0; i < count; ++i) {
        w->step();
        // What this step first draws with is compiled beside the steps, so its pictures come some steps later.
        for (bool compiles = !nothing_loads(*w); compiles; w->step()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            compiles = !nothing_loads(*w);
        }
        const Clock::time_point enough = Clock::now() + kPatience;
        while (busy()) {
            REQUIRE(Clock::now() < enough);
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    }
}

void Stage::run(RawEncoders& encoders) {
    w->step();
    ++encoders.steps;
    std::this_thread::sleep_for(std::chrono::milliseconds(8));
}

Stream& Stage::stream(Id id) {
    REQUIRE(streams_.contains(id.v));
    return *streams_[id.v];
}

const stream::Picture& Stage::picture(Id id) {
    const stream::Picture* p = pictures->picture(id);
    REQUIRE(p);
    return *p;
}

std::vector<uint8_t> Stage::pixels(Id id) {
    const stream::Picture& p = picture(id);
    std::vector<std::byte> bytes;
    REQUIRE(device()->read_buffer(p.pixels(), 0, uint64_t(p.surface().width) * p.surface().height * surface::kPixelBytes, bytes));
    std::vector<uint8_t> out(bytes.size());
    std::memcpy(out.data(), bytes.data(), bytes.size());
    return out;
}

std::vector<surface::Record> Stage::records(Id id) {
    Stream& s = stream(id);
    std::vector<surface::Record> out;
    std::lock_guard g(s.mu);
    for (size_t& i = read_[id.v]; i < s.puts.size(); ++i) {
        std::optional<surface::Record> r = surface::read(s.puts[i].bytes);
        REQUIRE(r);
        out.push_back(std::move(*r));
    }
    return out;
}

} // namespace streamtest
