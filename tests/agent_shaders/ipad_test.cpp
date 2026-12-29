#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "davinci/payloads.hpp"
#include "davinci/render/renderer.hpp"
#include "drawing.hpp"
#include "quic/forest.hpp"

// An agent's shader all the way: from its snippet to an iPad's renderer, and from there back to the agent why it can't be drawn.
using namespace agent_board;

namespace {

constexpr uint16_t kAuthor = 7;
constexpr uint64_t kBoard = 5;
constexpr uint32_t kSize = 256;
constexpr int kPatienceMs = int(std::chrono::duration_cast<std::chrono::milliseconds>(kPatience).count());

// What the renderer sees of an iPad's GPU; it draws nothing.
class NoPixels final : public render::Device {
public:
    uint32_t features() const override { return render::kAllFeatures; }
    render::Limits limits() const override {
        constexpr uint64_t kMost = uint64_t(1) << 30;
        return {16384, kMost, kMost, kMost, {1024, 1024, 1024}};
    }
    render::Code code() const override { return render::Code::Msl; }
    bool clip_y_down() const override { return false; }
    uint64_t binding_alignment() const override { return 256; }
    render::DeviceHandle create_buffer(const render::BufferInfo&) override { return ++made_; }
    render::DeviceHandle create_texture(const render::TextureInfo&) override { return ++made_; }
    render::DeviceHandle create_sampler(const render::SamplerInfo&) override { return ++made_; }
    std::function<render::DeviceHandle()> compile_pipeline(const render::PipelineInfo&, std::string*) override {
        return [this] { return ++made_; };
    }
    void destroy(render::DeviceHandle) override {}
    void write_buffer(render::DeviceHandle, uint64_t, std::span<const std::byte>) override {}
    void zero_buffer(render::DeviceHandle) override {}
    void copy_buffer(render::DeviceHandle, render::DeviceHandle, uint64_t, uint64_t) override {}
    void write_rows(render::DeviceHandle, uint32_t, std::span<const std::byte>) override {}
    void begin_render_pass(const render::RenderPassInfo&) override {}
    void end_render_pass() override {}
    void execute(const render::Call&) override {}
    bool submit(std::string*) override { return true; }
    bool read_texture(render::DeviceHandle, std::vector<std::byte>&) override { return false; }
    bool read_buffer(render::DeviceHandle, uint64_t, uint64_t, std::vector<std::byte>&) override { return false; }

private:
    render::DeviceHandle made_ = render::kNoHandle;
};

// A main node that saves its board and runs its agents' code, and that can start again from the disk.
struct SavingNode {
    ScratchDir dir;
    std::unique_ptr<SharedWorld> shared;
    quic_test::Machine machine;
    std::unique_ptr<board::Library> library;
    std::unique_ptr<save::Saver> saver;
    std::unique_ptr<CodeProcessController> controller;
    // What the author heard since this start.
    std::vector<std::string> notices;

    ~SavingNode() { stop(); }
    World& world() { return *machine.world; }
    void start(const std::string& listen) {
        const std::string saves = dir.path + "/board";
        shared = SharedWorld::create(kNodeDevice, test_place(), nullptr);
        REQUIRE(shared);
        save::Loaded loaded = save::load(saves, [&] { return shared->make_world(); });
        REQUIRE_MESSAGE(loaded.error.empty(), loaded.error);
        quic_test::Start options;
        options.listen = listen;
        options.sync.board = kBoard;
        options.world = loaded.world ? std::move(loaded.world) : board_world(*shared);
        options.world->payloads().backing = save::payload_reader(saves);
        machine = quic_test::main_node("shaders-main", std::move(options));
        library = std::make_unique<board::Library>(world());
        library->open();
        saver = std::make_unique<save::Saver>(world(), saves, kBoard);
        std::string error;
        controller = CodeProcessController::open(*shared, world(), library->root(), dir.path, test_settings(), &error);
        REQUIRE_MESSAGE(controller, error);
        notices.clear();
    }
    void stop() {
        controller.reset();
        saver.reset();
        library.reset();
        machine.stop();
        shared.reset();
    }
    size_t heard(const std::string& about) {
        for (std::string& n : controller->host().look(kAuthor).notices) notices.push_back(std::move(n));
        return size_t(std::count_if(notices.begin(), notices.end(), [&](const std::string& n) { return n.find(about) != std::string::npos; }));
    }
};

// An iPad with its library and its renderer.
struct Pad {
    quic_test::Machine machine;
    board::Library library{*machine.world};
    Id root = library.open();
    NoPixels device;
    render::Renderer renderer{*machine.world, device, library.order()};
    std::vector<render::Refusal> refused;

    explicit Pad(const quic_test::Machine& main) : machine(quic_test::joining("shaders-pad", MachineKind::IPad, main)) {}
    void draw() { refused = renderer.render({{kSize / 2.0, kSize / 2.0, 0}, 1, {float(kSize), float(kSize)}, 1}, device.create_texture({}), kSize, kSize).refused; }
    bool refuses_only(Id id) const { return refused.size() == 1 && refused[0].element == id; }
};

} // namespace

TEST_CASE("agents' shaders: an iPad that can't draw an entity has its author told, and after the main node's restart only of what still fails") {
    const std::string later = lacks("dv::board::Background"), never = lacks("test::Nothing");
    SavingNode node;
    node.start("127.0.0.1:0");
    const std::string address = quic_test::address_of(*node.machine.stack);
    Pad pad(node.machine);
    quic_test::Forest forest{node.machine, {&pad.machine}};
    const auto until = [&](const auto& done) {
        return forest.until(
            [&] {
                pad.draw();
                return done();
            },
            kPatienceMs);
    };
    const auto attached = [&] { return node.controller->host().attached() && !node.controller->host().retiring(); };
    const Id tree = quic_test::join(forest, pad.machine);
    REQUIRE(until(attached));

    Id works, fails;
    {
        World& w = node.world();
        works = w.create(tree);
        fails = w.create(tree);
        for (Id id : {works, fails}) w.set(id, Placement{});
        node.controller->host().compile(drawing(works, kGreenStripes), kAuthor);
        REQUIRE(until([&] { return w.has<RenderDescription>(works); }));
        const RenderDescription both = *w.get<RenderDescription>(works);
        w.set(fails, both);
        read_also(w, works, "dv::board::Background");
        read_also(w, fails, "test::Nothing");
        REQUIRE(until([&] { return node.heard(later) && node.heard(never); }));
        w.set(works, board::Background{});
        REQUIRE(until([&] { return pad.refuses_only(fails); }));
        forest.run(20);
        CHECK(node.heard(later) == 1);
        CHECK(node.heard(never) == 1);
    }

    node.stop();
    node.start(address);
    REQUIRE(until([&] { return attached() && node.machine.sync->joined(tree) && pad.machine.sync->run() == node.machine.sync->run(); }));
    REQUIRE(until([&] { return node.heard(never) != 0; }));
    for (int i = 0; i < 100; ++i) {
        forest.run(1);
        pad.draw();
    }
    CHECK(pad.refuses_only(fails));
    CHECK(node.heard(never) == 1);
    CHECK(node.heard(later) == 0);
}
