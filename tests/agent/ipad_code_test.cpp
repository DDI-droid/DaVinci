// Agents' own code on an iPad, with the programs the user runs: davinci-node, its code process, its agent process and davinci-clang, and an iPad over QUIC that runs WebAssembly.
#include <doctest/doctest.h>

#include <array>
#include <string>
#include <vector>

#include "davinci/ipad_code/ipad_code.hpp"
#include "davinci/lib/routing.hpp"
#include "davinci/lib/tree_systems.hpp"
#include "node_support.hpp"
#include "pad.hpp"

using namespace node_run;

namespace {

using dv::Id;
using dv::tree_systems::Listed;

// This falls and bounces, as high each time.
constexpr const char* kFalls = R"cpp(
struct Falls { float speed = 0; float bounce = 1; };
static void fall(dv::World& w) {
    const float seconds = 1 / dv::own_steps_per_second(w);
    w.query<dv::Placement, Falls>().each([&](dv::Id, dv::Placement& p, Falls& f) {
        f.speed -= 980 * seconds;
        p.pos.y += f.speed * seconds;
        if (p.pos.y > 0) return;
        p.pos.y = 0;
        f.speed = -f.speed * f.bounce;
    });
}
)cpp";
// With `ipad` as the machine.
constexpr const char* kPutBall = R"cpp(
        dv::Placement high;
        high.pos.y = 100;
        const dv::Id ball = w.create(ipad.id);
        w.set(ball, high);
        w.set(ball, Falls{});
        w.system(ipad, "fall", fall);
)cpp";

const std::string kIncludes = "#include \"agent/api.hpp\"\n#include \"davinci/framework.hpp\"\n#include \"davinci/lib/routing.hpp\"\n";

// Agent code that defines this, and does that for every iPad in a turn.
std::string for_every_ipad(const std::string& defines, const std::string& body) {
    return kIncludes + defines + R"cpp(
dv::code_process::once([](dv::World& w) {
    std::vector<dv::Machine> ipads;
    w.query<const dv::IPad>().each([&](dv::Id id, const dv::IPad&) { ipads.push_back({id}); });
    for (const dv::Machine ipad : ipads) {
        )cpp" + body + R"cpp(
    }
});
)cpp";
}

// The app, which can run agents' code.
struct App : Pad {
    explicit App(const Pairing& pairing, const std::string& name = "n7-app-pad") : Pad(pairing, {}, 0, name, &dv::ipad_code::add) {}
    Id ipad() { return machine.network->machine(); }
    bool joined() {
        return until([&] { return machine.sync->joined() && board() && quic_test::has_systems(machine); });
    }
    // What its tree's list says of one of the systems.
    Listed listed(const std::string& name) {
        for (const Listed& s : dv::tree_systems::read(w(), w().get<dv::TreeSystems>(ipad())->list).value_or(std::vector<Listed>()))
            if (s.name == name) return s;
        return {};
    }
    // The entity right under it that has the component, and its value there.
    Id with(const std::string& component) {
        Id found;
        const dv::TypeId t = w().store().find_type(component);
        if (t != dv::kNoType) w().children(ipad(), [&](Id id) { found = w().store().get(id, t) ? id : found; });
        return found;
    }
    template <class T> T value(const std::string& component) {
        const Id id = with(component);
        return id ? *static_cast<const T*>(w().store().get(id, w().store().find_type(component))) : T{};
    }
    double height() {
        const Id ball = with("Falls");
        const dv::Placement* at = ball ? w().get<dv::Placement>(ball) : nullptr;
        return at ? at->pos.y : 0;
    }
    // Down to the floor and up again.
    bool bounces() {
        const auto down = [&] { return with("Falls") && height() < 5; };
        return until(down) && until([&] { return height() > 50; });
    }
};

} // namespace

TEST_CASE("agents' code on an iPad: this falls and bounces there, goes on while the main node is gone, and is there again when both start again, on a new iPad too; its C++ stays on the main node") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log", again = dir.path + "/again.log";
    {
        Node node(board, log, kCompileMs, kForIPads);
        REQUIRE_MESSAGE(attached(board), text_of(log));
        App app(pairing_in(log));
        REQUIRE_MESSAGE(app.joined(), text_of(log));
        const Run put = clang(board, "", kIncludes + kFalls + "dv::code_process::on_add<dv::IPad>(\"a ball on each\", [](dv::World& w, dv::Id id) {\n    const dv::Machine ipad{id};\n" + kPutBall +
                                             "}, dv::also_existing);\n");
        REQUIRE_MESSAGE(put.code == 0, put.output);
        REQUIRE_MESSAGE(app.bounces(), (put.output + text_of(log)));
        CHECK(app.w().has_system("fall"));
        const dv::Store& store = app.w().store();
        CHECK(store.type(store.find_type("Falls")).source.view().empty());
        node.stop();
        CHECK(app.bounces());
    }
    Node node(board, again, kCompileMs, kForIPads);
    REQUIRE_MESSAGE(attached(board), text_of(again));
    App app(found_in(again));
    REQUIRE_MESSAGE(app.joined(), text_of(again));
    CHECK_MESSAGE(app.bounces(), text_of(again));
    App other(pairing_in(again), "falls-other");
    REQUIRE_MESSAGE(other.joined(), text_of(again));
    CHECK_MESSAGE(other.bounces(), text_of(again));
}

TEST_CASE("agents' code on an iPad: a snippet's top level puts it there too; tapping this toggles that, and the main node has it") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log";
    Node node(board, log, kCompileMs, kForIPads);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    App app(pairing_in(log));
    REQUIRE_MESSAGE(app.joined(), text_of(log));
    const Run put = clang(board, "", kIncludes + "constexpr dv::Machine kIPad{dv::Id(" + std::to_string(app.ipad().v) + "ull)};\n" + R"cpp(
struct Lamp { bool on = false; };
dv::code_process::once([](dv::World& w) { w.set(w.create(kIPad.id), Lamp{}); });
dv::code_process::on<dv::input::Tap>(kIPad, "toggle", [](dv::World& w, dv::Id tapped, const dv::input::Tap&) {
    if (auto lamp = w.try_write<Lamp>(tapped)) lamp->on = !lamp->on;
});
dv::code_process::system(kIPad, "seldom", [](dv::World&) {}, dv::code_process::every(5));
dv::code_process::replace_system(kIPad, "dv.video.clock", [](dv::World&) {});
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    REQUIRE_MESSAGE(app.until([&] { return app.with("Lamp") && app.w().has_observer("toggle"); }), (put.output + text_of(log)));
    CHECK(app.w().how_often("seldom") == dv::every(5));
    CHECK(app.listed("dv.video.clock").code);
    CHECK(app.w().has_system("dv.video.clock"));
    app.w().emit(app.with("Lamp"), dv::input::Tap{});
    app.run(1);
    CHECK(app.value<bool>("Lamp"));
    const std::string look = for_every_ipad("", "w.query<const Lamp>().each([](dv::Id, const Lamp& lamp) { dv::code_process::print(lamp.on ? \"lit\" : \"dark\"); });");
    CHECK(app.until([&] { return clang(board, "", look).output.find("lit") != std::string::npos; }));
    app.w().emit(app.with("Lamp"), dv::input::Tap{});
    app.run(1);
    CHECK_FALSE(app.value<bool>("Lamp"));
}

TEST_CASE("agents' code on an iPad: when a component it uses gets another field, it goes on with new code and the values it had") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log";
    Node node(board, log, kCompileMs, kForIPads);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    App app(pairing_in(log));
    REQUIRE_MESSAGE(app.joined(), text_of(log));
    const Run put = clang(board, "", for_every_ipad(kFalls, kPutBall));
    REQUIRE_MESSAGE(app.bounces(), (put.output + text_of(log)));
    const dv::Hash128 before = app.listed("fall").code;
    const Id ball = app.with("Falls");
    const Run changed = clang(board, "", "struct Falls { float speed = 0; float bounce = 1; float spin = 4; };\n");
    REQUIRE_MESSAGE(changed.code == 0, changed.output);
    REQUIRE_MESSAGE(app.until([&] { return app.listed("fall").code && app.listed("fall").code != before; }), (changed.output + text_of(log)));
    CHECK(app.with("Falls") == ball);
    CHECK(app.value<std::array<float, 3>>("Falls")[2] == 4);
    CHECK_MESSAGE(app.bounces(), text_of(log));

    // Nothing but the iPad runs it, and a change that it doesn't fit is refused for that.
    const Run unfit = clang(board, "", "struct Falls { float spin = 4; };\n");
    CHECK(unfit.code != 0);
    CHECK_MESSAGE(unfit.output.find("doesn't fit") != std::string::npos, unfit.output);
    CHECK_MESSAGE(app.bounces(), text_of(log));
    CHECK(app.w().has_system("fall"));
}

TEST_CASE("agents' code on an iPad: what never ends is off there, also when the iPad comes back; its author is told, and corrected code runs") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log";
    Node node(board, log, kCompileMs, kForIPads);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    {
        App app(pairing_in(log));
        REQUIRE_MESSAGE(app.joined(), text_of(log));
        const Run put = clang(board, "", for_every_ipad("", "w.system(ipad, \"endless\", [](dv::World&) { for (volatile int i = 0;; i = i + 1) {} });"));
        REQUIRE_MESSAGE(put.code == 0, put.output);
        REQUIRE_MESSAGE(app.until([&] { return app.listed("endless").crashed && !app.w().has_system("endless"); }), (put.output + text_of(log)));
        std::string told;
        CHECK(app.until([&] {
            told += clang(board, "--status").output;
            return told.find("endless is off on iPad") != std::string::npos;
        }));
        CHECK_MESSAGE(told.find("it ran for longer than 0.1 s") != std::string::npos, told);
        app.library.reset();
        app.machine.stop();
    }
    App app(found_in(log));
    REQUIRE_MESSAGE(app.joined(), text_of(log));
    app.run(20);
    CHECK(app.listed("endless").crashed);
    CHECK_FALSE(app.w().has_system("endless"));

    const Run corrected = clang(board, "", for_every_ipad("", "w.replace_system(ipad, \"endless\", [](dv::World&) {});"));
    CHECK_MESSAGE(corrected.code == 0, corrected.output);
    CHECK_MESSAGE(app.until([&] { return app.w().has_system("endless"); }), (corrected.output + text_of(log)));
    app.run(20);
    CHECK(app.w().has_system("endless"));
    CHECK_FALSE(app.listed("endless").crashed);
}

TEST_CASE("agents' code on an iPad: what can't go into its tree is refused with the reason, and a system for the main node's own tree runs there") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log";
    Node node(board, log, kCompileMs, kForIPads);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    App app(pairing_in(log));
    REQUIRE_MESSAGE(app.joined(), text_of(log));
    const Run put = clang(board, "", for_every_ipad("static void idle(dv::World&) {}\n", R"cpp(
        w.system(ipad, "beside", idle, dv::asynchronous);
        w.system(ipad, "at once", idle, dv::once());
        w.system(ipad, "dv.derive", idle);
        w.replace_system(ipad, "nobody", idle);
        w.system(dv::Machine{dv::root(w)}, "nowhere", idle);
        w.system(dv::Machine{dv::kMainMachine}, "here", idle);
    )cpp"));
    CHECK_MESSAGE(put.code == 0, put.output);
    for (const char* why : {"system beside is not put", "an asynchronous system has a process of its own", "system at once is not put", "none there runs once",
                            "system dv.derive is not put", "taken there by DaVinci's own", "system nobody is not put", "none of that name to replace", "this is no iPad"})
        CHECK_MESSAGE(put.output.find(why) != std::string::npos, (std::string(why) + " is missing in: " + put.output));
    app.run(50);
    for (const char* name : {"beside", "at once", "nobody", "here"}) CHECK_MESSAGE(app.listed(name).name.empty(), name);
    const Run look = clang(board, "", for_every_ipad("", "for (const auto& s : w.systems(dv::Machine{dv::kMainMachine})) if (s.name == \"here\") dv::code_process::print(\"it is here\");"));
    CHECK_MESSAGE(look.output.find("it is here") != std::string::npos, look.output);
}
