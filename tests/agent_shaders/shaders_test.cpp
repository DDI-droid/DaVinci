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
#include "drawing.hpp"
#include "render/slang_compiler.hpp"
#include "slow_files.hpp"

#if DV_RENDER_NODE
#include "gpu/gpu_device.hpp"
#include "gpu/render_whole.hpp"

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

constexpr Vec4 kGreen{0, 1, 0, 1}, kOrange{1, 0.25f, 0, 1};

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

// Whether a payload and all it names are here; what isn't is asked for.
bool all_here(World& w, Hash128 h) {
    const PayloadBytes* bytes = w.payloads().fetch(h, w.step_number());
    if (!bytes) return false;
    const std::vector<Hash128> named = named_payloads(*bytes);
    return std::all_of(named.begin(), named.end(), [&](Hash128 n) { return all_here(w, n); });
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

    // What the author hears about this, each notice once.
    std::vector<std::string> heard(const std::string& about) {
        std::vector<std::string> notices = code_process_controller->host().look(kAuthor).notices;
        std::erase_if(notices, [&](const std::string& n) { return n.find(about) == std::string::npos; });
        return notices;
    }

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
        // The look is read beside the steps, and what follows looks at it at once.
        if (const RenderDescription* look = world->get<RenderDescription>(square)) REQUIRE(step_until([&] { return all_here(*world, look->description); }));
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
        const RenderResult result = render_whole(*b_.world, *renderer_, {{kSize / 2.0, kSize / 2.0, 0}, 1, {float(kSize), float(kSize)}, 1}, target_, kSize, kSize);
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

// Draws what can't be drawn, for this reason; without a device it is written as an iPad would.
void fail_to_draw(Board& b, Viewer& screen, const std::string& name, const std::string& why) {
    if (const std::vector<Refusal> refused = screen.draw(name); !refused.empty()) {
        CHECK(refused[0].reason == why);
        return;
    }
    RenderFailure failure{b.world->get<RenderDescription>(b.square)->description.lo, {}};
    std::strncpy(failure.why, why.c_str(), sizeof(failure.why) - 1);
    b.world->set(b.square, failure);
}

// The call that brings the green stripes.
std::string brings_stripes() { return "dv::code_process::shader(w, R\"slang(" + kGreenStripes + ")slang\")"; }

// A system that shows this on `counted` once it has its shader.
std::string shows_with(Board& b, const std::string& shader, const std::string& shown) {
    return system_snippet("shows", b.counted, "if (" + shader + ".lo) r->hz = float(" + shown + ");");
}

bool comes_to(Board& b, float shown) {
    return b.step_until([&] { return b.count() == shown; });
}

// The same once more on a board that opens from the disk.
bool comes_to_again(Board& b, float shown) {
    b.restart();
    b.world->set(b.counted, StepRate{0});
    return b.attach() && comes_to(b, shown);
}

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

    // Metal source that came out the same for both stays.
    std::vector<Hash128> unused = before;
    std::erase_if(unused, [&](Hash128 h) { return std::find(now.begin(), now.end(), h) != now.end(); });
    b.run(3 * kGrace + 3);
    CHECK(held(*b.world, unused) == 0);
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
    const std::string why = "the shader has no parameter 'entities'";
    fail_to_draw(b, screen, "agent-shader-failed", why);
    b.run(10);
    screen.draw("agent-shader-failed");
    b.run(10);
    const std::vector<std::string> told = b.heard(why);
    REQUIRE(told.size() == 1);
    CHECK_MESSAGE(told[0].find("for agent 7: ") == 0, told[0]);
    CHECK_MESSAGE(told[0].find(std::to_string(b.square.v)) != std::string::npos, told[0]);
}

TEST_CASE("agents' shaders: an author hears why a drawing failed also when the board has yet to read that drawing from its files") {
    SlowFiles files({}, std::chrono::milliseconds(100));
    Board b;
    REQUIRE(b.hand_in(drawing(b.square, kGreenStripes)).ok);
    b.step();
    const Hash128 look = b.world->get<RenderDescription>(b.square)->description;
    const PayloadBytes* bytes = b.world->payloads().get(look);
    REQUIRE(bytes);
    files.files = [look, kept = std::vector<std::byte>(bytes->begin(), bytes->end())](Hash128 h, std::vector<std::byte>& out) {
        if (h == look) out = kept;
        return h == look;
    };
    b.world->remove<RenderDescription>(b.square);
    b.run(3 * kGrace + 3);
    REQUIRE_FALSE(b.world->payloads().has(look));

    b.world->payloads().backing = files.reader();
    b.world->set(b.square, RenderDescription{look});
    RenderFailure failure{look.lo, {}};
    std::strcpy(failure.why, "no reason but this test");
    b.world->set(b.square, failure);
    std::vector<std::string> told;
    CHECK(b.step_until([&] { return !(told = b.heard(failure.why)).empty(); }));
    REQUIRE(told.size() == 1);
    CHECK_MESSAGE(told[0].find("for agent 7: ") == 0, told[0]);
}

TEST_CASE("agents' shaders: after a restart nobody is told again of a drawing that works by now") {
    Board b;
    REQUIRE(b.hand_in(drawing(b.square, kGreenStripes)).ok);
    b.step();
    read_also(*b.world, b.square, "dv::board::Background");
    b.step();
    const std::string why = lacks("dv::board::Background");
    {
        Viewer screen(b);
        fail_to_draw(b, screen, "agent-shader-lacks", why);
        b.run(10);
        CHECK(b.heard(why).size() == 1);
        b.world->set(b.square, board::Background{});
        CHECK(screen.draw("agent-shader-has").empty());
        screen.check_stripes(kGreen);
        b.run(10);
    }
    b.restart();
    Viewer again(b);
    CHECK(again.draw("agent-shader-has-restarted").empty());
    again.check_stripes(kGreen);
    b.run(10);
    CHECK(b.heard(why).empty());
}

TEST_CASE("agents' shaders: code reads the shader it brought in its next turn too, when only a description it put names it") {
    Board b;
    const CompileResult r = b.hand_in(R"cpp(#include "agent/api.hpp"
#include "davinci/framework.hpp"
#include "davinci/render/shader.hpp"

constexpr const char* kStripes = R"slang()cpp" + kGreenStripes + R"cpp()slang";

dv::code_process::system("reads", [](dv::World& w) {
    static dv::Hash128 shader;
    static int turns = 0;
    ++turns;
    if (turns == 1) {
        shader = dv::code_process::shader(w, kStripes);
        dv::render::Pipeline p;
        p.shader = shader;
        p.vertex = "corners";
        p.fragment = "colour";
        dv::render::Description d;
        d.pipelines = {p};
        put(w, d);
    }
    if (turns == 2) w.write<dv::StepRate>()cpp" + id_of(b.counted) + R"cpp()->hz = dv::render::get_shader(w, shader) ? 1 : -1;
});
)cpp");
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    REQUIRE(b.step_until([&] { return b.count() != 0; }));
    CHECK(b.count() == 1);
}

TEST_CASE("agents' shaders: code compiled again for a component's new field still has its shader, after a restart too") {
    Board b;
    const std::string square = id_of(b.square);
    REQUIRE(b.hand_in(std::string(kHeaders) + "struct Wave { float height = 1; };\ndv::code_process::once([](dv::World& w) { w.set(" + square + ", Wave{}); });\n").ok);
    REQUIRE(b.hand_in(shows_with(b, brings_stripes(), "w.get<Wave>(" + square + ") ? sizeof(Wave) : 0")).ok);
    CHECK(comes_to(b, 4));
    REQUIRE(b.hand_in(std::string(kHeaders) + "struct Wave { float height = 1, length = 2; };\n").ok);
    CHECK(comes_to(b, 8));
    CHECK(comes_to_again(b, 8));
}

TEST_CASE("agents' shaders: a function of code at rest has its shader once later code calls it, after a restart too") {
    Board b;
    std::string made = "dv::Hash128 made(dv::World& w) { return " + brings_stripes() + "; }\n";
    SUBCASE("a function that stays in its own library") {}
    SUBCASE("an inline function, which is in its caller's library") { made = "inline " + made; }
    REQUIRE(b.hand_in(kHeaders + made + "dv::code_process::once([](dv::World&) {});\n").ok);
    // It has run, so from here on it isn't loaded.
    b.restart();
    REQUIRE(b.attach());
    REQUIRE(b.hand_in(shows_with(b, "made(w)", "1")).ok);
    CHECK(comes_to(b, 1));
    CHECK(comes_to_again(b, 1));
}
