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

// Code that puts the iPad's own at its top level.
std::string with_ipad(Id ipad) { return kIncludes + "constexpr dv::Machine kIPad{dv::Id(" + std::to_string(ipad.v) + "ull)};\n"; }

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
    const Run put = clang(board, "", with_ipad(app.ipad()) + R"cpp(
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

TEST_CASE("agents' code on an iPad: where one name stands for other code on the main node than on the iPad, each runs its own") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log";
    Node node(board, log, kCompileMs, kForIPads);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    App app(pairing_in(log));
    REQUIRE_MESSAGE(app.joined(), text_of(log));
    const Run put = clang(board, "", with_ipad(app.ipad()) + R"cpp(
struct MainHeard { int32_t by = 0; };
struct IPadHeard { int32_t by = 0; };
struct MainRan { int32_t by = 0; };
struct IPadRan { int32_t by = 0; };
dv::code_process::once([](dv::World& w) {
    const dv::Id all = w.create(kIPad.id);
    w.set(all, MainHeard{});
    w.set(all, IPadHeard{});
    w.set(all, MainRan{});
    w.set(all, IPadRan{});
});
dv::code_process::on<dv::input::Tap>("toggle", [](dv::World& w, dv::Id id, const dv::input::Tap&) {
    if (auto heard = w.try_write<MainHeard>(id)) heard->by = 1 + w.device();
});
dv::code_process::on<dv::input::Tap>(kIPad, "toggle", [](dv::World& w, dv::Id id, const dv::input::Tap&) {
    if (auto heard = w.try_write<IPadHeard>(id)) heard->by = 1 + w.device();
});
dv::code_process::system(kIPad, "mark", [](dv::World& w) { w.query<IPadRan>().each([&](dv::Id, IPadRan& ran) { ran.by = 1 + w.device(); }); });
dv::code_process::system("mark", [](dv::World& w) { w.query<MainRan>().each([&](dv::Id, MainRan& ran) { ran.by = 1 + w.device(); }); });
)cpp");
    REQUIRE_MESSAGE(put.code == 0, put.output);
    const int32_t main = 1 + dv::kMainMachine.device(), ipad = 1 + app.w().device();
    const auto by = [&](const char* component) { return app.value<int32_t>(component); };
    CHECK_MESSAGE(app.until([&] { return by("MainRan") && by("IPadRan"); }), (put.output + text_of(log)));
    CHECK(by("MainRan") == main);
    CHECK(by("IPadRan") == ipad);
    REQUIRE_MESSAGE(app.until([&] { return app.with("IPadHeard") && app.w().has_observer("toggle"); }), text_of(log));
    app.w().emit(app.with("IPadHeard"), dv::input::Tap{});
    app.run(1);
    CHECK(by("IPadHeard") == ipad);
    CHECK(by("MainHeard") == 0);
    const Run tap = clang(board, "", kIncludes + "dv::code_process::once([](dv::World& w) { w.query<const MainHeard>().each([&](dv::Id id, const MainHeard&) { w.send(id, dv::input::Tap{}); }); });\n");
    CHECK_MESSAGE(app.until([&] { return by("MainHeard") == main; }), (tap.output + text_of(log)));
    CHECK(by("IPadHeard") == ipad);
}

TEST_CASE("agents' code on an iPad: a new version that is handed in while the iPad is away runs there once it is back") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log";
    Node node(board, log, kCompileMs, kForIPads);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    App app(pairing_in(log));
    REQUIRE_MESSAGE(app.joined(), text_of(log));
    const auto version = [](const std::string& n) { return "\"tell\", [](dv::World& w) { w.query<Version>().each([](dv::Id, Version& v) { v.is = " + n + "; }); });\n"; };
    const Run first = clang(board, "", with_ipad(app.ipad()) + "struct Version { int32_t is = 0; };\ndv::code_process::once([](dv::World& w) { w.set(w.create(kIPad.id), Version{}); });\n" +
                                           "dv::code_process::system(kIPad, " + version("1"));
    REQUIRE_MESSAGE(app.until([&] { return app.value<int32_t>("Version") == 1; }), (first.output + text_of(log)));
    app.machine.stack->pause();
    const Run second = clang(board, "", kIncludes + "dv::code_process::replace_system(kIPad, " + version("2"));
    REQUIRE_MESSAGE(second.code == 0, second.output);
    app.run(20);
    CHECK(app.value<int32_t>("Version") == 1);
    app.machine.stack->unpause();
    CHECK_MESSAGE(app.until([&] { return app.value<int32_t>("Version") == 2; }), (second.output + text_of(log)));
}

TEST_CASE("agents' code on an iPad: what an agent wrote is off there too while the agent is switched off") {
    ScratchDir dir;
    const std::string board = dir.path + "/board", log = dir.path + "/node.log";
    Node node(board, log, kCompileMs, kForIPads);
    REQUIRE_MESSAGE(attached(board), text_of(log));
    App app(pairing_in(log));
    REQUIRE_MESSAGE(app.joined(), text_of(log));
    std::string said;
    for (const char* agent : {"7", "8"})
        said += clang(board, std::string("--agent ") + agent, for_every_ipad("", std::string("w.system(ipad, \"of agent ") + agent + "\", [](dv::World&) {});")).output;
    const auto of = [&](const char* name) { return app.w().has_system(name); };
    REQUIRE_MESSAGE(app.until([&] { return of("of agent 7") && of("of agent 8"); }), (said + text_of(log)));
    const Run off = clang(board, "", kIncludes + "dv::code_process::enable_author(7, false);\n");
    CHECK_MESSAGE(app.until([&] { return !of("of agent 7"); }), (off.output + text_of(log)));
    CHECK(of("of agent 8"));
    const Run on = clang(board, "", kIncludes + "dv::code_process::enable_author(7, true);\n");
    CHECK_MESSAGE(app.until([&] { return of("of agent 7"); }), (on.output + text_of(log)));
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

    // Also with code that does fit it, unless that is handed in to replace the one there.
    std::string springs = kFalls;
    for (size_t at; (at = springs.find("bounce")) != std::string::npos;) springs.replace(at, 6, "spring");
    const dv::Hash128 there = app.listed("fall").code;
    const Run added = clang(board, "", with_ipad(app.ipad()) + springs + "dv::code_process::system(kIPad, \"fall\", fall);\n");
    CHECK(added.code != 0);
    CHECK_MESSAGE(added.output.find("doesn't fit") != std::string::npos, added.output);
    CHECK_MESSAGE(app.bounces(), (added.output + text_of(log)));
    const Run replaced = clang(board, "", with_ipad(app.ipad()) + springs + "dv::code_process::replace_system(kIPad, \"fall\", fall);\n");
    CHECK_MESSAGE(replaced.code == 0, replaced.output);
    CHECK(app.until([&] { return app.listed("fall").code && app.listed("fall").code != there; }));
    CHECK_MESSAGE(app.bounces(), (replaced.output + text_of(log)));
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
        w.system(ipad, "dv.lifetime", idle);
        w.system(ipad, "dv.derive", idle);
        w.replace_system(ipad, "dv.text.changed", idle);
        w.replace_system(ipad, "nobody", idle);
        w.system(ipad, "dv.sync", idle);
        w.replace_system(ipad, "dv.order", idle);
        w.system(dv::Machine{dv::root(w)}, "nowhere", idle);
        w.system(dv::Machine{dv::kMainMachine}, "here", idle);
        dv::Machine none;
        w.system(none, "for none", idle);
        w.replace_system(none, "dv.ink.shape", idle);
    )cpp"));
    CHECK_MESSAGE(put.code == 0, put.output);
    for (const char* why : {"system beside is not put", "an asynchronous system has a process of its own", "system at once is not put", "none there runs once",
                            "system dv.lifetime is not put", "taken there by DaVinci's own", "system dv.derive is not put", "system dv.text.changed is not put",
                            "agents' code can't change it: it has to see every step", "system nobody is not put", "none of that name to replace", "this is no iPad", "system dv.sync is not put",
                            "agents' code can't change it: a machine needs it before its list can arrive", "no system named dv.order there to replace: it is one of DaVinci's observers",
                            "for none is not put into the tree of machine 0", "dv.ink.shape is not put into the tree of machine 0", "is no machine whose tree has systems"})
        CHECK_MESSAGE(put.output.find(why) != std::string::npos, (std::string(why) + " is missing in: " + put.output));
    app.run(50);
    for (const char* name : {"beside", "at once", "nobody", "here", "for none"}) CHECK_MESSAGE(app.listed(name).name.empty(), name);
    CHECK_FALSE(app.listed("dv.text.changed").code);
    const Run top = clang(board, "", kIncludes + "static void idle(dv::World&) {}\nconstexpr dv::Machine kNone{};\ndv::code_process::system(kNone, \"at the top\", idle);\n");
    CHECK_MESSAGE(top.code != 0, top.output);
    CHECK_MESSAGE(top.output.find("is no machine whose tree has systems") != std::string::npos, top.output);
    const Run look = clang(board, "", for_every_ipad("", "for (const auto& s : w.systems(dv::Machine{dv::kMainMachine})) dv::code_process::print(\"[\" + s.name + (s.author.agent ? \" by an agent]\" : \"]\"));"));
    CHECK_MESSAGE(look.output.find("[here by an agent]") != std::string::npos, look.output);
    CHECK_MESSAGE(look.output.find("[dv.ink.shape]") != std::string::npos, look.output);
    for (const char* name : {"[for none", "[at the top"}) CHECK_MESSAGE(look.output.find(name) == std::string::npos, look.output);
    const Run later = clang(board, "", for_every_ipad("struct Later { int32_t n = 0; };\n", "w.set(w.create(ipad.id), Later{});"));
    CHECK_MESSAGE(app.until([&] { return bool(app.with("Later")); }), (later.output + text_of(log)));
}
