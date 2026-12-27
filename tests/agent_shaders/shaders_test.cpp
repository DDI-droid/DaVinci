#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>

#include "agent/agent_board.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/renderer.hpp"
#include "davinci/save.hpp"
#include "render/slang_compiler.hpp"

#if DV_RENDER_NODE
#include "gpu/gpu_device.hpp"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"
#endif

// Agents' own shaders, from a snippet to the screen.
using namespace agent_board;
using namespace dv::render;

namespace {

constexpr uint32_t kSize = 256;
constexpr float kSquare = 128;
constexpr uint64_t kGrace = 600;
constexpr uint16_t kAuthor = 7;

// A shader that fills an entity's bounds with stripes of a colour, on a paler one.
std::string stripes(const std::string& colour) {
    return R"(import davinci;

ConstantBuffer<View> view;
StructuredBuffer<Element> entity;

struct Varyings {
    float4 position : SV_Position;
    float2 local : LOCAL;
};

[shader("vertex")]
Varyings corners(uint vertex : SV_VertexID) {
    float2 corner = float2(float(vertex & 1u), float((vertex >> 1u) & 1u));
    Varyings o;
    o.local = lerp(entity[0].bmin.xy, entity[0].bmax.xy, corner);
    o.position = clip_position(view, from_camera(view, entity[0], float3(o.local, 0.0)));
    return o;
}

[shader("fragment")]
float4 colour(Varyings i) : SV_Target {
    float paler = fmod(i.local.x + i.local.y + 1024.0, 16.0) < 8.0 ? 1.0 : 0.6;
    return float4(float3()" + colour + R"() * paler, 1.0);
}
)";
}

constexpr Vec4 kGreen{0, 1, 0, 1}, kOrange{1, 0.25f, 0, 1};
const std::string kGreenStripes = stripes("0.0, 1.0, 0.0"), kOrangeStripes = stripes("1.0, 0.25, 0.0");

// A snippet that gives an entity a drawing by this shader; `entity` is the shader's name for the entity's record.
std::string drawing(Id id, const std::string& slang, const std::string& entity = "entity") {
    return R"cpp(#include "agent/api.hpp"
#include "davinci/render/shader.hpp"

using namespace dv::render;

constexpr const char* kStripes = R"slang()cpp" + slang + R"cpp()slang";

Resource from_world(const char* name, Kind kind, Source source) {
    Resource r;
    r.name = name;
    r.kind = kind;
    r.origin = Origin::World;
    r.world.source = source;
    return r;
}

dv::code_process::once([](dv::World& w) {
    Pipeline p;
    p.shader = dv::code_process::shader(w, kStripes);
    p.vertex = "corners";
    p.fragment = "colour";
    p.topology = Topology::TriangleStrip;
    Command draw;
    draw.pipeline = 0;
    draw.binds = {{"view", 1}, {")cpp" + entity + R"cpp(", 2}};
    draw.count[0] = Count::of(4);
    Pass pass;
    pass.name = "stripes";
    pass.color = {{0, Load::Keep, {}}};
    pass.commands = {draw};
    Description d;
    d.resources = {from_world("target", Kind::Texture, Source::Target), from_world("view", Kind::Buffer, Source::View),
                   from_world("entity", Kind::Buffer, Source::Element)};
    d.pipelines = {p};
    d.passes = {pass};
    w.set()cpp" + id_of(id) + R"cpp(, dv::RenderDescription{put(w, d), {128, 128}});
});
)cpp";
}

// Its record first, then its code.
std::vector<Hash128> shader_of(World& w, Id id) {
    const RenderDescription* named = w.get<RenderDescription>(id);
    REQUIRE(named);
    const std::optional<Description> d = get(w, named->description);
    REQUIRE(d);
    REQUIRE(d->pipelines.size() == 1);
    const std::optional<Shader> s = get_shader(w, d->pipelines[0].shader);
    REQUIRE(s);
    std::vector<Hash128> out{d->pipelines[0].shader, s->spirv};
    for (const EntryPoint& e : s->entries) out.push_back(e.msl);
    return out;
}

size_t held(World& w, const std::vector<Hash128>& payloads) {
    return size_t(std::count_if(payloads.begin(), payloads.end(), [&](Hash128 h) { return w.payloads().has(h); }));
}

struct Board : AgentBoard {
    std::string saves = dir.path + "/board";
    std::unique_ptr<save::Saver> saver = std::make_unique<save::Saver>(*world, saves, 1);
    Id square = make_square();

    Board() { REQUIRE(attach()); }

    Id make_square() {
        const Id id = world->create(root);
        Placement p;
        p.pos = {(kSize - kSquare) / 2, (kSize - kSquare) / 2, 0};
        world->set(id, p);
        return id;
    }

    CompileResult hand_in(const std::string& source) { return compile(source, kAuthor); }

    // As the board runs, which now and then frees what nothing uses.
    void run(uint64_t steps) {
        for (uint64_t i = 0; i < steps; ++i) {
            step();
            world->payloads().sweep(world->step_number(), kGrace);
        }
    }

    void restart() {
        restart_from_disk(*this, saver, saves);
        world->step();
    }
};

#if DV_RENDER_NODE
// The board as the node draws it on lavapipe; nothing where there is no Vulkan device.
class Viewer {
public:
    explicit Viewer(Board& b) : b_(b), d_(gpu::draws_scenes() ? gpu::device() : nullptr) {
        if (!d_) return;
        target_ = d_->create_texture({kSize, kSize, kWorkingFormat, kUseAttachment | kUseSampled});
        renderer_ = std::make_unique<Renderer>(*b.world, *d_, b.library->order());
    }
    ~Viewer() {
        if (d_) d_->destroy(target_);
    }

    // What it refused, by name.
    std::vector<Refusal> draw(const std::string& name) {
        if (!d_) return {};
        const RenderResult result = renderer_->render({{kSize / 2.0, kSize / 2.0, 0}, 1, {float(kSize), float(kSize)}, 1}, target_, kSize, kSize);
        std::vector<std::byte> bytes;
        REQUIRE(d_->read_texture(target_, bytes));
        half_.resize(bytes.size() / sizeof(uint16_t));
        std::memcpy(half_.data(), bytes.data(), bytes.size());
        keep_picture(name);
        return result.refused;
    }
    // Whether the middle of the square is one of the two stripes of this colour.
    void check_stripes(Vec4 colour) const {
        if (!d_) return;
        const size_t at = (size_t(kSize / 2) * kSize + kSize / 2) * 4;
        const float got[4] = {from_half(half_[at]), from_half(half_[at + 1]), from_half(half_[at + 2]), from_half(half_[at + 3])};
        INFO("the middle is " << got[0] << " " << got[1] << " " << got[2] << " " << got[3]);
        const auto is = [&](float paler) {
            const float want[4] = {colour.x * paler, colour.y * paler, colour.z * paler, 1};
            return std::equal(got, got + 4, want, [](float a, float b) { return std::abs(a - b) < 0.01f; });
        };
        CHECK((is(1.0f) || is(0.6f)));
    }

private:
    void keep_picture(const std::string& name) const {
        const char* dir = std::getenv(gpu::kExportDir);
        if (!dir) return;
        std::vector<uint8_t> px(half_.size());
        for (size_t i = 0; i < px.size(); ++i) px[i] = uint8_t(std::clamp(from_half(half_[i]), 0.0f, 1.0f) * 255 + 0.5f);
        std::filesystem::create_directories(dir);
        stbi_write_png((std::filesystem::path(dir) / (name + ".png")).c_str(), int(kSize), int(kSize), 4, px.data(), int(kSize) * 4);
    }

    Board& b_;
    Device* d_;
    DeviceHandle target_ = kNoHandle;
    std::unique_ptr<Renderer> renderer_;
    std::vector<uint16_t> half_;
};
#else
struct Viewer {
    explicit Viewer(Board&) {}
    std::vector<Refusal> draw(const std::string&) { return {}; }
    void check_stripes(Vec4) const {}
};
#endif

// The line of a snippet that a text is on.
std::string line_of(const std::string& source, const std::string& text) {
    const size_t at = source.find(text);
    REQUIRE(at != std::string::npos);
    return std::to_string(1 + std::count(source.begin(), source.begin() + ptrdiff_t(at), '\n'));
}

} // namespace

TEST_CASE("agents' shaders: a drawing shows by the shader its snippet brought, after 1,000 steps and a restart too") {
    Board b;
    const CompileResult r = b.hand_in(drawing(b.square, kGreenStripes));
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    b.step();
    const std::vector<Hash128> shader = shader_of(*b.world, b.square);
    CHECK(held(*b.world, shader) == 4);

    // Metal's and Vulkan's code are those the node makes of the same Slang.
    SlangCompiler slang({DV_SHADERS_DIR});
    std::optional<Compiled> same = slang.compile("stripes", kGreenStripes, nullptr);
    REQUIRE(same);
    CHECK(store(*test_world(0, kTestReserve), *same) == shader[0]);

    {
        Viewer screen(b);
        CHECK(screen.draw("agent-shader").empty());
        screen.check_stripes(kGreen);
    }
    b.run(1000);
    CHECK(held(*b.world, shader) == 4);
    b.restart();
    CHECK(shader_of(*b.world, b.square) == shader);
    for (Hash128 h : shader) CHECK(b.world->payloads().fetch(h));
    Viewer again(b);
    CHECK(again.draw("agent-shader-restarted").empty());
    again.check_stripes(kGreen);
}

TEST_CASE("agents' shaders: a mistake comes back with its line in the snippet, and costs only that snippet") {
    Board b;
    REQUIRE(b.hand_in(drawing(b.square, kGreenStripes)).ok);
    b.step();
    const std::vector<Hash128> before = shader_of(*b.world, b.square);

    const std::string source = drawing(b.square, stripes("0.0, 1.0, misspelled"));
    const CompileResult broken = b.hand_in(source);
    CHECK_FALSE(broken.ok);
    CHECK_MESSAGE(broken.diagnostics.find("snippet-2:" + line_of(source, "misspelled") + ":") != std::string::npos, broken.diagnostics);
    CHECK_MESSAGE(broken.diagnostics.find("undefined identifier 'misspelled'") != std::string::npos, broken.diagnostics);
    CHECK(shader_of(*b.world, b.square) == before);

    CHECK(b.hand_in(drawing(b.square, kOrangeStripes)).ok);
}

TEST_CASE("agents' shaders: a new version replaces the old one while it is drawn, and the old one is freed, and can come back") {
    Board b;
    REQUIRE(b.hand_in(drawing(b.square, kGreenStripes)).ok);
    b.step();
    const std::vector<Hash128> before = shader_of(*b.world, b.square);
    Viewer screen(b);
    CHECK(screen.draw("agent-shader-old").empty());
    screen.check_stripes(kGreen);

    const auto sent = std::chrono::steady_clock::now();
    REQUIRE(b.hand_in(drawing(b.square, kOrangeStripes)).ok);
    std::printf("RESULT a drawing with a new shader runs %.0f ms after it was sent\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - sent).count());
    b.step();
    const std::vector<Hash128> now = shader_of(*b.world, b.square);
    CHECK(now[0] != before[0]);
    CHECK(screen.draw("agent-shader-new").empty());
    screen.check_stripes(kOrange);

    b.run(3 * kGrace + 3);
    CHECK(held(*b.world, before) == 0);
    CHECK(held(*b.world, now) == 4);

    // Back to the first look, whose shader the board has let go of.
    REQUIRE(b.hand_in(drawing(b.square, kGreenStripes)).ok);
    b.step();
    CHECK(shader_of(*b.world, b.square) == before);
    CHECK(screen.draw("agent-shader-old-again").empty());
    screen.check_stripes(kGreen);
}

TEST_CASE("agents' shaders: whoever wrote a drawing that a machine can't draw is told why, once") {
    Board b;
    // The shader has no parameter of that name, which only shows when it is drawn.
    REQUIRE(b.hand_in(drawing(b.square, kGreenStripes, "entities")).ok);
    b.step();
    Viewer screen(b);
    std::string why = "the shader has no parameter 'entities'";
    if (const std::vector<Refusal> refused = screen.draw("agent-shader-failed"); refused.empty()) {
        // No device here: as an iPad would write it.
        RenderFailure failure{b.world->get<RenderDescription>(b.square)->description.lo, {}};
        std::strncpy(failure.why, why.c_str(), sizeof(failure.why) - 1);
        b.world->set(b.square, failure);
    } else {
        CHECK(refused[0].reason == why);
    }
    b.run(10);
    screen.draw("agent-shader-failed");
    b.run(10);
    const std::vector<std::string> notices = b.code_process_controller->host().look(kAuthor).notices;
    const auto about = [&](const std::string& n) { return n.find(why) != std::string::npos; };
    REQUIRE(std::count_if(notices.begin(), notices.end(), about) == 1);
    const std::string told = *std::find_if(notices.begin(), notices.end(), about);
    CHECK_MESSAGE(told.find("for agent 7: ") == 0, told);
    CHECK_MESSAGE(told.find(std::to_string(b.square.v)) != std::string::npos, told);
}
