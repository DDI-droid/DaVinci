#include <doctest/doctest.h>

#include <algorithm>
#include <cstring>
#include <sstream>

#include "agent/commands.hpp"
#include "agent/turn_commands.hpp"
#include "agent_board.hpp"
#include "assets.hpp"
#include "davinci/bytes.hpp"
#include "davinci/lib/ink.hpp"
#include "davinci/lib/media.hpp"
#include "davinci/lib/order.hpp"
#include "davinci/lib/text.hpp"
#include "davinci/lib/wires.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/gpu_scene.hpp"
#include "davinci/save.hpp"
#include "pairing.hpp"
#include "quic/forest.hpp"
#include "red_png.hpp"

using namespace dv;
using namespace dv::code_process;
using namespace agent_board;

namespace writes_test {
struct Note {
    Hash128 text;
};
struct Ping {
    int32_t n = 0;
};
// No DV_FIELDS: its layout comes from the compiled-layout lookup, as an agent struct's does.
struct FakeRate {
    double hz;
};
} // namespace writes_test
DV_FIELDS(writes_test::Note, text)
DV_FIELDS(writes_test::Ping, n)

namespace {

using writes_test::FakeRate;
using writes_test::Note;
using writes_test::Ping;

// The board's world and agent code's deferred world over the same store, as the board and code processes hold them.
struct Pair {
    std::unique_ptr<World> home = World::create(kNodeDevice, kTestReserve);
    World agent{&home->store()};
    TurnCommands commands{agent};
    board::Library library{*home};
    Id root = library.open();
};

// The board's own StepRate under its name, laid out as a double: a reshape agent code may not make.
const TypeDesc* fake_rate(std::string_view cxx_name) {
    static const TypeDesc d = [] {
        TypeDesc desc;
        desc.name = Reflect<StepRate>::name;
        desc.size = sizeof(FakeRate);
        desc.align = alignof(FakeRate);
        desc.fields = {{"hz", 0, 8, 1, Scalar::F64}};
        return desc;
    }();
    return cxx_name == dv::detail::cxx_name<FakeRate>() ? &d : nullptr;
}

} // namespace

TEST_CASE("turn commands: a deferred world's turn, applied by the board process, leaves the board as the code meant") {
    Pair p;
    World& home = *p.home;
    Id kept = home.create(p.root);
    home.set(kept, StepRate{1});
    Id gone = home.create(p.root);
    home.step();

    Id a = p.agent.create(p.root);
    p.agent.set(a, StepRate{5});
    Id kid = p.agent.create(a);
    p.agent.set(kid, StepRate{6});
    p.agent.remove<StepRate>(kid);
    p.agent.write<StepRate>(kept)->hz = 2;
    Id twin = p.agent.copy(kept, p.root);
    CHECK(p.agent.destroy(gone));
    // Values in place at once; nothing structural until the board process applies the turn.
    CHECK(home.get<StepRate>(kept)->hz == 2);
    CHECK_FALSE(home.alive(a));
    CHECK(home.alive(gone));

    CommandsApplied r = apply_commands(home, p.commands.take());
    CHECK(r.error.empty());
    CHECK(r.applied == 7);
    CHECK(r.refused == 0);
    REQUIRE(home.alive(a));
    CHECK(home.parent(a) == p.root);
    CHECK(home.get<StepRate>(a)->hz == 5);
    CHECK(home.parent(kid) == a);
    CHECK_FALSE(home.has<StepRate>(kid));
    REQUIRE(home.alive(twin));
    CHECK(home.get<StepRate>(twin)->hz == 2);
    CHECK_FALSE(home.alive(gone));
    CHECK(p.commands.take().empty());
}

TEST_CASE("turn commands: a payload agent code stores reaches the board before the component that names it") {
    Pair p;
    World& home = *p.home;
    Id e = home.create(p.root);
    const char text[] = "a payload from agent code";
    Hash128 h = p.agent.payloads().put(text, sizeof(text));
    CHECK(p.agent.set(e, Note{h}));
    CHECK_FALSE(home.payloads().has(h));

    CommandsApplied r = apply_commands(home, p.commands.take());
    CHECK(r.error.empty());
    CHECK(r.refused == 0);
    const std::vector<std::byte>* got = home.payloads().get(h);
    REQUIRE(got);
    REQUIRE(got->size() == sizeof(text));
    CHECK(std::memcmp(got->data(), text, sizeof(text)) == 0);
    REQUIRE(home.has<Note>(e));
    CHECK(home.get<Note>(e)->text == h);
}

TEST_CASE("turn commands: ink, text and an image agent code makes with the library reach the board whole") {
    Pair p;
    World& home = *p.home;
    std::vector<ink::Sample> line;
    for (int i = 0; i <= 30; ++i) line.push_back({float(i) * 3, 0, 0.5f, float(i) * 4});
    const Id direct = ink::create(home, line, ink::Brush{}, ink::Pen{}, Placement{}, p.root);
    home.step();

    Placement at;
    at.pos = {7, 0, 0};
    const Id stroke = ink::create(p.agent, line, ink::Brush{}, ink::Pen{}, at, p.root);
    CHECK_FALSE(ink::create(p.agent, {}, ink::Brush{}, ink::Pen{}, at, p.root));
    const std::vector<std::byte> inter = read_asset("fonts/InterVariable.ttf");
    const Id words = text::create(p.agent, "Hi", text::add_font(p.agent, inter.data(), inter.size()), text::Style{}, at, p.root);
    const Id picture = image::create(p.agent, kRedPng, sizeof(kRedPng), at, p.root);
    REQUIRE(stroke);
    REQUIRE(words);
    REQUIRE(picture);

    CommandsApplied r = apply_commands(home, p.commands.take());
    CHECK(r.error.empty());
    CHECK(r.refused == 0);
    home.step();
    for (const Id made : {stroke, words, picture}) {
        REQUIRE(home.alive(made));
        CHECK(home.parent(made) == p.root);
        CHECK(home.get<Placement>(made)->pos.x == 7);
    }
    REQUIRE(home.get<ink::Stroke>(stroke));
    CHECK(home.get<ink::Stroke>(stroke)->complete);
    CHECK(home.get<ink::Stroke>(stroke)->outline == home.get<ink::Stroke>(direct)->outline);
    CHECK(home.get<ink::Stroke>(stroke)->samples == home.get<ink::Stroke>(direct)->samples);
    CHECK(ink::outline(home, stroke).size() == home.get<ink::Stroke>(stroke)->noutline);
    CHECK(text::glyph_runs(home, words).glyphs.size() == 2);
    REQUIRE(home.get<image::Image>(picture));
    CHECK(home.get<image::Image>(picture)->width == 4);
}

TEST_CASE("turn commands: a write to an entity in a machine's tree applies on the main node, and an event goes through the board process's own routing") {
    Pair p;
    World& home = *p.home;
    Id theirs(3, 1);
    REQUIRE(home.create_with_id(theirs, p.root));
    home.set(theirs, StepRate{1});
    Id ours = home.create(p.root);
    std::vector<int32_t> heard;
    home.on<Ping>([&](World&, Id id, const Ping& ping) {
        if (id == ours) heard.push_back(ping.n);
    });
    home.step();

    CHECK(p.agent.set(theirs, StepRate{9}));
    CHECK(p.agent.send(ours, Ping{7}));
    // An event to an entity on the main node goes on too, so the board process's observers hear it.
    CHECK(heard.empty());
    CommandsApplied r = apply_commands(home, p.commands.take());
    CHECK(r.error.empty());
    CHECK(r.refused == 0);
    CHECK(home.get<StepRate>(theirs)->hz == 9);
    home.step();
    CHECK(heard == std::vector<int32_t>{7});
}

TEST_CASE("turn commands: nothing the code process sends is trusted: ids it never reserved, wrong sizes, unknown kinds") {
    Pair p;
    World& home = *p.home;
    Id kept = home.create(p.root);
    home.set(kept, StepRate{4});
    Id unreserved(kNodeDevice, home.store().next_counter(kNodeDevice) + 100);
    Id foreign(3, 1);
    CommandBuffer cb;
    for (Id id : {unreserved, foreign})
        cb.add(uint16_t(Command::Create), [&](Writer& w) {
            w.id(id);
            w.id(p.root);
        });
    cb.add(uint16_t(Command::Set), [&](Writer& w) {
        std::byte half[2] = {};
        w.id(kept);
        w.u32(home.type<StepRate>());
        w.u8(1);
        w.bytes(half, sizeof(half));
    });
    cb.add(uint16_t(Command::Set), [&](Writer& w) {
        w.id(kept);
        w.u32(0x7FFFFFFF);
        w.u8(0);
        w.bytes(nullptr, 0);
    });
    CommandsApplied r = apply_commands(home, cb.take());
    CHECK(r.error.empty());
    CHECK(r.applied == 4);
    CHECK(r.refused == 4);
    CHECK_FALSE(home.alive(unreserved));
    CHECK_FALSE(home.alive(foreign));
    CHECK(home.get<StepRate>(kept)->hz == 4);

    cb.add(999, [](Writer& w) { w.u8(1); });
    CHECK(apply_commands(home, cb.take()).error.find("unknown kind 999") != std::string::npos);
    cb.add(uint16_t(Command::Destroy), [](Writer& w) { w.u8(1); });
    CHECK(apply_commands(home, cb.take()).error.find("malformed") != std::string::npos);
    CHECK(home.alive(kept));
}

TEST_CASE("turn commands: agent code cannot give one of the board's own types a new layout") {
    Pair p;
    World& home = *p.home;
    Id e = home.create(p.root);
    home.set(e, StepRate{3});
    size_t types = home.store().type_count();
    set_compiled_layouts(fake_rate);
    CHECK(p.agent.set(e, FakeRate{8}));
    set_compiled_layouts(nullptr);
    CommandsApplied r = apply_commands(home, p.commands.take());
    CHECK(r.error.empty());
    CHECK(r.refused == 2);
    CHECK(home.store().type_count() == types);
    CHECK(home.get<StepRate>(e)->hz == 3);
}

TEST_CASE("agent writes: a once-action's creates, copies and deletes are queued in its turn and reach the board at its end") {
    AgentBoard b;
    REQUIRE(b.attach());
    std::string snippet = std::string(kHeaders) + "#include <string>\n" +
                          "dv::code_process::once([](dv::World& w) {\n"
                          "    dv::Id a = w.create(" + id_of(b.root) + ");\n"
                          "    w.set(a, dv::StepRate{5});\n"
                          "    dv::Id kid = w.create(a);\n"
                          "    dv::Id twin = w.copy(" + id_of(b.counted) + ", " + id_of(b.root) + ");\n"
                          "    w.destroy(" + id_of(b.other) + ");\n"
                          "    dv::code_process::print(std::string(w.alive(a) ? \"applied\" : \"queued\") + \" \" + std::to_string(a.v) + \" \" +\n"
                          "                     std::to_string(kid.v) + \" \" + std::to_string(twin.v) + \"\\n\");\n"
                          "});\n";
    CompileResult r = b.compile(snippet);
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    std::istringstream said(r.output);
    std::string state;
    uint64_t a = 0, kid = 0, twin = 0;
    said >> state >> a >> kid >> twin;
    CHECK_MESSAGE(state == "queued", r.output);
    World& w = *b.world;
    REQUIRE(w.alive(Id(a)));
    CHECK(Id(a).device() == kNodeDevice);
    CHECK(w.parent(Id(a)) == b.root);
    CHECK(w.get<StepRate>(Id(a))->hz == 5);
    CHECK(w.parent(Id(kid)) == Id(a));
    REQUIRE(w.alive(Id(twin)));
    CHECK(w.has<StepRate>(Id(twin)));
    CHECK_FALSE(w.alive(b.other));
}

TEST_CASE("agent writes: a struct agent code defines is a component laid out by the compiler, registered on first use") {
    AgentBoard b;
    REQUIRE(b.attach());
    std::string snippet = std::string(kHeaders) + "struct Spin { float rate; int turns; };\n" +
                          "dv::code_process::system(\"spin\", [](dv::World& w) {\n"
                          "    dv::Id e = " + id_of(b.counted) + ";\n"
                          "    if (!w.has<Spin>(e)) w.set(e, Spin{1.5f, 0});\n"
                          "    else w.write<Spin>(e)->turns += 1;\n"
                          "});\n";
    CompileResult r = b.compile(snippet);
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    const Store& s = b.world->store();
    REQUIRE(b.step_until([&] { return s.find_type("Spin") != kNoType; }));
    TypeId t = s.find_type("Spin");
    CHECK(s.type(t).source.view() == "struct Spin { float rate; int turns; }");
    REQUIRE(s.type(t).fields.size() == 2);
    for (int i = 0; i < 5; ++i) b.step();
    struct {
        float rate;
        int32_t turns;
    } spin{};
    const void* v = s.get(b.counted, t);
    REQUIRE(v);
    std::memcpy(&spin, v, sizeof(spin));
    CHECK(spin.rate == 1.5f);
    CHECK(spin.turns >= 4);
}

TEST_CASE("agent writes: a payload a once-action stores, and an event it sends, reach the board through the board process") {
    AgentBoard b;
    std::vector<int32_t> heard;
    b.world->on<Ping>([&](World&, Id, const Ping& ping) { heard.push_back(ping.n); });
    REQUIRE(b.attach());
    std::string snippet = std::string(kHeaders) + "#include \"davinci/payloads.hpp\"\n" +
                          "namespace writes_test { struct Note { dv::Hash128 text; }; struct Ping { int n; }; }\n"
                          "dv::code_process::once([](dv::World& w) {\n"
                          "    dv::Hash128 h = w.payloads().put(\"hello from agent code\", 21);\n"
                          "    w.set(" + id_of(b.counted) + ", writes_test::Note{h});\n"
                          "    w.send(" + id_of(b.counted) + ", writes_test::Ping{7});\n"
                          "});\n";
    CompileResult r = b.compile(snippet);
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    REQUIRE(b.world->has<Note>(b.counted));
    const std::vector<std::byte>* got = b.world->payloads().get(b.world->get<Note>(b.counted)->text);
    REQUIRE(got);
    CHECK(std::string(reinterpret_cast<const char*>(got->data()), got->size()) == "hello from agent code");
    REQUIRE(b.step_until([&] { return !heard.empty(); }));
    CHECK(heard == std::vector<int32_t>{7});
}

TEST_CASE("agent writes: loops over queries in agent code mark what they wrote, and the board collects each value once a step") {
    struct Spin {
        float rate;
        int32_t turns;
    };
    std::vector<Id> all, every_third, spun, rated;
    AgentBoard b;
    World& w = *b.world;
    const Store& s = w.store();
    for (uint32_t i = 0; i < 2 * kBlockRows; ++i) w.set(w.create(b.root), StepRate{0});
    w.query<const StepRate>().each([&](Id e, const StepRate&) { all.push_back(e); });
    for (size_t i = 0; i < all.size(); i += 3) every_third.push_back(all[i]);
    std::sort(all.begin(), all.end());
    std::sort(every_third.begin(), every_third.end());
    w.system(World::Phase::Publish, "test.marks", [&](World& wd) {
        spun.clear();
        rated.clear();
        for (const Change& c : wd.step_changes()) {
            if (c.type == wd.store().find_type("Spin")) spun.push_back(c.id);
            if (c.type == wd.type<StepRate>()) rated.push_back(c.id);
        }
        std::sort(spun.begin(), spun.end());
        std::sort(rated.begin(), rated.end());
    });
    REQUIRE(b.attach());
    CompileResult r = b.compile(std::string(kHeaders) + "struct Spin { float rate; int turns; };\n"
                                "dv::code_process::once([](dv::World& w) {\n"
                                "    w.query<const dv::StepRate>().each([&](dv::Id e, const dv::StepRate&) { w.set(e, Spin{1.5f, 0}); });\n"
                                "});\n"
                                "dv::code_process::system(\"spin\", [](dv::World& w) {\n"
                                "    w.query<Spin>().each([](dv::Id, Spin& s) { s.turns += 1; });\n"
                                "    int n = 0;\n"
                                "    w.query<dv::StepRate>().each_tracked([&](dv::Id, dv::Mut<dv::StepRate> rate) { if (n++ % 3 == 0) rate->hz += 1; });\n"
                                "});\n");
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    for (int i = 0; i < 2; ++i) b.step();
    CHECK(spun == all);
    CHECK(rated == every_third);
    const TypeId spin = s.find_type("Spin");
    REQUIRE(spin != kNoType);
    const int32_t turns = static_cast<const Spin*>(s.get(b.counted, spin))->turns;
    CHECK(turns > 0);
    for (Id e : all) REQUIRE(static_cast<const Spin*>(s.get(e, spin))->turns == turns);
}

TEST_CASE("agent writes: boxes a once-action makes take their order keys before that step's systems run, each above the ones made before it") {
    AgentBoard b;
    World& w = *b.world;
    const Id below = w.create(b.root);
    w.set(below, Placement{});
    std::vector<std::pair<Id, order::Key>> seen;
    w.system("test.keys", [&](World& wd) {
        wd.query<const Placement>().each([&](Id id, const Placement& p) {
            const bool known = std::any_of(seen.begin(), seen.end(), [&](const auto& s) { return s.first == id; });
            if (!known && wd.parent(id) == b.root) seen.emplace_back(id, order::key_of(p));
        });
    });
    REQUIRE(b.attach());
    REQUIRE(seen.size() == 1);
    CompileResult r = b.compile(std::string(kHeaders) + "dv::code_process::once([](dv::World& w) {\n"
                                "    for (int i = 0; i < 3; ++i) w.set(w.create(" + id_of(b.root) + "), dv::Placement{});\n"
                                "});\n");
    REQUIRE_MESSAGE(r.ok, r.diagnostics);
    REQUIRE(seen.size() == 4);
    std::sort(seen.begin(), seen.end());
    order::Index made_before;
    for (const auto& [id, key] : seen) {
        CHECK(key == order::after_last(made_before, b.root, id));
        CHECK(key == order::key_of(*w.get<Placement>(id)));
        made_before.update(w, id);
    }
}

TEST_CASE("agent writes: what an agent's system and observer write keeps that agent as its author") {
    AgentBoard b;
    World& w = *b.world;
    std::vector<uint16_t> by_system, by_observer;
    w.system(World::Phase::Publish, "test.authors", [&](World& wd) {
        for (const Change& c : wd.step_changes()) {
            if (c.type != wd.type<StepRate>()) continue;
            if (c.id == b.counted) by_system.push_back(c.author.agent);
            if (c.id == b.other) by_observer.push_back(c.author.agent);
        }
    });
    REQUIRE(b.attach());
    constexpr uint16_t kAgent = 7;
    b.code_process_controller->host().compile(system_snippet("counts", b.counted, "r->hz += 1;") +
                                                   "namespace writes_test { struct Ping { int n; }; }\n"
                                                   "dv::code_process::on<writes_test::Ping>(\"hears\", [](dv::World& w, dv::Id, const writes_test::Ping&) {\n"
                                                   "    w.write<dv::StepRate>(" + id_of(b.other) + ")->hz += 1;\n"
                                                   "});\n",
                                               kAgent);
    REQUIRE(b.step_until([&] { return w.has_system("counts"); }));
    by_system.clear();
    by_observer.clear();
    w.emit(b.other, Ping{1});
    b.step();
    CHECK(by_system == std::vector<uint16_t>{kAgent});
    CHECK(by_observer == std::vector<uint16_t>{kAgent});
}

namespace {

using Names = std::vector<std::string>;

std::string joined(const Names& names) {
    std::string out;
    for (const std::string& name : names) out += (out.empty() ? "" : ", ") + name;
    return out;
}

// The named systems in the order one step runs them; one that runs in several rounds counts once.
Names order_of(World& w, Names names) {
    std::sort(names.begin(), names.end());
    Names ran;
    for (const std::string& name : names) {
        CHECK_MESSAGE(w.has_system(name), name);
        w.system_before(name, "before " + name, [&ran, name](World&) {
            if (std::find(ran.begin(), ran.end(), name) == ran.end()) ran.push_back(name);
        });
    }
    w.step();
    for (const std::string& name : names) w.remove_system("before " + name);
    MESSAGE(joined(ran));
    return ran;
}

// A main node's parts, each opened when the test says so.
struct NodeParts {
    ScratchDir dir;
    std::unique_ptr<SharedWorld> shared = SharedWorld::create(kNodeDevice, test_place(), nullptr);
    quic_test::Machine main;
    std::unique_ptr<board::Library> library;
    std::unique_ptr<save::Saver> saver;
    std::unique_ptr<wires::Wires> event_wires;
    std::unique_ptr<CodeProcessController> controller;
    pairing::Paired paired{dir.path + "/paired"};
    std::unique_ptr<pairing::Invitation> invitation;

    explicit NodeParts(bool saver_before_payloads = false) {
        quic_test::Start start;
        start.world = board_world(*shared);
        if (saver_before_payloads) {
            open_saver(*start.world);
            REQUIRE_FALSE(start.world->has_system("dv.payloads"));
        }
        main = quic_test::main_node("phases-main", std::move(start));
        main.sync.reset();
        main.world->system("test.systems", [](World&) {});
        main.world->system(World::Phase::Observers, "test.observers", [](World&) {});
    }
    ~NodeParts() {
        invitation.reset();
        controller.reset();
        event_wires.reset();
        main.sync.reset();
        saver.reset();
        library.reset();
    }
    void open_library() {
        library = std::make_unique<board::Library>(*main.world);
        library->open();
    }
    void open_saver(World& w) { saver = std::make_unique<save::Saver>(w, dir.path + "/board", 1); }
    void open_sync() {
        sync::SyncConfig config;
        config.main = true;
        main.sync = std::make_unique<sync::TreeSync>(*main.world, *main.network, config);
    }
    void open_wires() { event_wires = std::make_unique<wires::Wires>(*main.world, *main.network); }
    void open_code_process() {
        std::string error;
        controller = CodeProcessController::open(*shared, *main.world, library ? library->root() : kMainMachine, dir.path, test_settings(), &error);
        REQUIRE_MESSAGE(controller, error);
    }
    void open_pairing() {
        invitation = std::make_unique<pairing::Invitation>(*main.world, paired, main.stack->key(), dir.path + "/node.sock", [] { return std::string(); },
                                                           [](const std::string&) {});
    }
};

const Names kNodeOrder = {
    "dv.code_process", "dv.pairing", "dv.order.made", "dv.network", "dv.sync", "dv.receive_events", "test.systems", "test.observers", "dv.sync.stamp",
    "dv.code_process.observers", "dv.payloads", "dv.text.changed", "dv.derive", "dv.save", "dv.sync.send", "dv.send_events",
};
const Names kPadOrder = {"dv.order.made", "dv.network", "dv.sync", "dv.receive_events", "dv.payloads", "dv.text.changed", "dv.derive", "dv.sync.send",
                         "dv.send_events", "dv.scene"};

} // namespace

TEST_CASE("phases: the parts of a node's step run in one order, whichever is opened first") {
    NodeParts n;
    SUBCASE("as the node opens them") {
        n.open_library();
        n.open_saver(*n.main.world);
        n.open_sync();
        n.open_wires();
        n.open_code_process();
        n.open_pairing();
    }
    SUBCASE("as the tests open them: sync, then the saver, then the library") {
        n.open_sync();
        n.open_saver(*n.main.world);
        n.open_library();
        n.open_pairing();
        n.open_code_process();
        n.open_wires();
    }
    SUBCASE("the other way round") {
        n.open_pairing();
        n.open_code_process();
        n.open_wires();
        n.open_sync();
        n.open_saver(*n.main.world);
        n.open_library();
    }
    CHECK(joined(order_of(*n.main.world, kNodeOrder)) == joined(kNodeOrder));
}

TEST_CASE("phases: a saver opened before payloads are first used still runs after them") {
    NodeParts n(true);
    n.open_library();
    n.open_sync();
    n.open_wires();
    n.open_code_process();
    n.open_pairing();
    CHECK(joined(order_of(*n.main.world, kNodeOrder)) == joined(kNodeOrder));
}

TEST_CASE("phases: the parts of an iPad's step run in the node's order as its app opens them, the scene last; a second scene of the world follows it too") {
    const std::string nowhere = "127.0.0.1:9#" + std::string(64, 'a');
    quic_test::Machine pad = quic_test::joining("phases-pad", MachineKind::IPad, nowhere);
    World& w = *pad.world;
    board::Library library(w);
    library.open();
    const wires::Wires event_wires(w, *pad.network);
    render::GpuScene scene(w, library.order());
    CHECK(joined(order_of(w, kPadOrder)) == joined(kPadOrder));
    {
        render::GpuScene second(w, library.order());
        CHECK(w.has_system("dv.scene.2"));
    }
    CHECK_FALSE(w.has_system("dv.scene.2"));
    CHECK(w.has_system("dv.scene"));
}
