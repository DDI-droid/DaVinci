#include <doctest/doctest.h>

#include <algorithm>

#include "agent_code.hpp"
#include "assets.hpp"
#include "davinci/copy.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/order.hpp"
#include "davinci/lib/text.hpp"

using namespace dv;
using namespace dv::code_process;
using namespace agent_board;

namespace calls_test {
struct Knock {
    int32_t n = 0;
};
struct Hinge {
    float angle = 0;
};
} // namespace calls_test
DV_FIELDS(calls_test::Knock, n)
DV_FIELDS(calls_test::Hinge, angle)

namespace {

using calls_test::Hinge;
using calls_test::Knock;
using Names = std::vector<std::string>;

// A function of an agent's that adds to the entity's StepRate each time it runs.
std::string adds(const std::string& name, Id e, const std::string& by = "1") {
    return name + "(dv::World& w) { w.write<dv::StepRate>(" + id_of(e) + ")->hz += " + by + "; }\n";
}

// Code that runs once, now.
std::string now(const std::string& body) { return "dv::code_process::once([](dv::World& w) { " + body + " });\n"; }

// The test's types as agents' code defines them for itself.
const std::string kTypes = "namespace calls_test { struct Knock { int n; }; struct Hinge { float angle; }; }\n";

// The body of a function that adds to the entity's StepRate.
std::string plus(Id e, const std::string& what) { return "{ w.write<dv::StepRate>(" + id_of(e) + ")->hz += " + what + "; }\n"; }

// The systems in Systems that aren't DaVinci's, in the order they run.
Names agents_order(World& w) {
    Names out;
    for (const World::SystemInfo& s : w.systems())
        if (s.phase == World::Phase::Systems && !s.name.starts_with("dv.") && s.name != "system_main_board_agent") out.push_back(s.name);
    return out;
}

} // namespace

TEST_CASE("agent calls: a system added in a turn runs its function, static function or lambda, also in a fresh code process and after a restart") {
    AgentBoard b;
    REQUIRE(b.attach());
    const Id named = counter(b), hidden = counter(b), lambda = counter(b);
    compile_as(b, 7, kHeaders + adds("void named", named) + adds("static void hidden", hidden) +
                         "void add_all(dv::World& w) {\n"
                         "    w.system(\"named\", named);\n"
                         "    w.system(\"hidden\", hidden);\n"
                         "    w.system(\"lambda\", [](dv::World& w) { w.write<dv::StepRate>(" + id_of(lambda) + ")->hz += 1; });\n"
                         "}\n"
                         "dv::code_process::once(add_all);\n");
    const auto run_on = [&] {
        const float was[] = {b.count(named), b.count(hidden), b.count(lambda)};
        steps(b, 10);
        CHECK(b.count(named) == was[0] + 10);
        CHECK(b.count(hidden) == was[1] + 10);
        CHECK(b.count(lambda) == was[2] + 10);
    };
    run_on();
    CHECK(info_of(*b.world, "named").author.agent == 7);
    // One snippet later a function is still the same one.
    compile_as(b, 8, kHeaders + now("w.system(\"named again\", named);"));
    reload(b);
    const float was = b.count(named);
    steps(b, 5);
    CHECK(b.count(named) == was + 10);
    compile_as(b, 8, kHeaders + now("w.remove_system(\"named again\");"));
    run_on();
    reopen(b);
    run_on();
    CHECK(b.notices("no longer loads") == 0);
}

TEST_CASE("agent calls: a snippet's static functions and helpers are handed in by its own code and by later snippets, also in a fresh code process and after a restart") {
    AgentBoard b;
    REQUIRE(b.attach());
    const Id shared = counter(b), own = counter(b);
    float shared_by = 2, owned_by = 0;
    std::string again = top_level("system(\"later\", tick)");
    SUBCASE("a function, by a later snippet") {
        compile_as(b, 7, kHeaders + adds("static void tick", shared) + top_level("system(\"a\", tick)"));
        compile_as(b, 8, kHeaders + top_level("system(\"b\", tick)"));
    }
    SUBCASE("a function, by a function and the top level of one snippet") {
        compile_as(b, 7, kHeaders + adds("static void tick", shared) + "void add_a(dv::World& w) { w.system(\"a\", tick); }\n" + top_level("system(\"b\", tick)") +
                             top_level("once(add_a)"));
    }
    SUBCASE("a helper that hands in a lambda, by a later snippet with a lambda of its own") {
        compile_as(b, 7, kHeaders + ("static void hand_in(dv::World& w, const char* name) { w.system(name, [](dv::World& w) " + plus(shared, "1") + "); }\n") + now("hand_in(w, \"a\");"));
        compile_as(b, 8, kHeaders + now("hand_in(w, \"b\");") + top_level("system(\"c\", [](dv::World& w) " + plus(own, "1") + ")"));
        owned_by = 1;
        again = now("hand_in(w, \"later\");");
    }
    const auto run_on = [&] {
        const float was = b.count(shared), had = b.count(own);
        steps(b, 10);
        CHECK(b.count(shared) == was + 10 * shared_by);
        CHECK(b.count(own) == had + 10 * owned_by);
    };
    run_on();
    reload(b);
    run_on();
    reopen(b);
    run_on();
    // The compiler is a new one by now, and has only read the code that hands it in here.
    compile_as(b, 9, kHeaders + again);
    ++shared_by;
    run_on();
    CHECK(b.notices("no longer loads") == 0);
}

TEST_CASE("agent calls: what a turn asks for is done in the order it was written, systems, observers and entities together") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    const Id early = w.create(b.root), late = w.create(b.root), first = counter(b), second = counter(b);
    const auto on_add = [&](const std::string& name, Id counts) { return "w.on_add<calls_test::Hinge>(\"" + name + "\", [](dv::World& w, dv::Id) " + plus(counts, "1") + ");"; };
    const auto hinge = [&](Id e) { return "w.set(" + id_of(e) + ", calls_test::Hinge{1});"; };
    const CompileResult r = compile_as(b, 7, kHeaders + kTypes + now("w.remove_observer(\"dv.parent_gone\"); w.system(\"dv.parent_gone\");" + on_add("first", first) + hinge(early) +
                                                                      on_add("second", second) + hinge(late)));
    steps(b, 2);
    CHECK(r.output == "");
    CHECK(b.notices("dv.parent_gone") == 0);
    CHECK(w.has_observer("dv.parent_gone"));
    CHECK(b.count(first) == 2);
    CHECK(b.count(second) == 1);
}

TEST_CASE("agent calls: when a function that two systems share crashes, both are off and both agents are told") {
    AgentBoard b;
    REQUIRE(b.attach());
    compile_as(b, 7, "#include <cstdlib>\n" + std::string(kHeaders) + "void dies(dv::World&) { std::abort(); }\n");
    compile_as(b, 8, kHeaders + now("w.system(\"theirs\", dies, dv::every(100000));"));
    compile_as(b, 7, kHeaders + now("w.system(\"mine\", dies);"));
    REQUIRE(b.step_until([&] { return info_of(*b.world, "mine").crashed; }));
    CHECK(info_of(*b.world, "theirs").crashed);
    const Names notices = b.code_process_controller->host().look().notices;
    const auto told = [&](const std::string& what) { return std::count_if(notices.begin(), notices.end(), [&](const std::string& n) { return n.find(what) != std::string::npos; }); };
    CHECK(told("for agent 7: system mine: its code crashed") == 1);
    CHECK(told("for agent 8: system theirs: its code crashed") == 1);
}

TEST_CASE("agent calls: system_before and system_after place a system from a turn, and a restart puts it back in its place") {
    AgentBoard b;
    REQUIRE(b.attach());
    compile_as(b, 7, kHeaders + adds("void f", b.counted, "0") +
                         now("w.system(\"last\", f); w.system_before(\"test.before\", \"second\", f); w.system_before(\"second\", \"first\", f);"
                             "w.system_after(\"test.before\", \"fourth\", f); w.system_after(\"test.before\", \"third\", f, dv::every(9));"
                             "w.system(dv::World::Phase::Publish, \"publishes\", f);"));
    b.step();
    const Names order{"first", "second", "test.before", "third", "fourth", "last"};
    CHECK(agents_order(*b.world) == order);
    CHECK(info_of(*b.world, "third").how_often == every(9));
    CHECK(info_of(*b.world, "publishes").phase == World::Phase::Publish);
    reopen(b);
    CHECK(agents_order(*b.world) == order);
    CHECK(info_of(*b.world, "publishes").phase == World::Phase::Publish);
}

TEST_CASE("agent calls: a turn replaces, slows down, switches off and removes systems, and switches an agent off") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    const Id once_a_step = counter(b), ten = counter(b);
    compile_as(b, 7, kHeaders + adds("void one", once_a_step) + adds("void ten", ten, "10") + "dv::code_process::system(\"a\", one);\n" +
                         "dv::code_process::system(\"b\", one);\n");
    compile_as(b, 7, kHeaders + now("w.replace_system(\"a\", ten);"));
    float was = b.count(ten);
    steps(b, 3);
    CHECK(b.count(ten) == was + 30);

    compile_as(b, 7, kHeaders + now("w.set_how_often(\"a\", dv::every(5)); w.enable_system(\"b\", false);"));
    CHECK(info_of(w, "a").how_often == every(5));
    CHECK_FALSE(info_of(w, "b").on);
    compile_as(b, 7, kHeaders + now("w.enable_system(\"b\", true); w.remove_system(\"a\");"));
    CHECK_FALSE(w.has_system("a"));
    CHECK(info_of(w, "b").on);

    compile_as(b, 8, kHeaders + now("w.enable_author(7, false);"));
    CHECK_FALSE(w.author_enabled(7));
    was = b.count(once_a_step);
    steps(b, 3);
    CHECK(b.count(once_a_step) == was);
    compile_as(b, 8, kHeaders + now("w.enable_author(7, true);"));
    CHECK(w.author_enabled(7));

    // Removed for good, also when the board opens again.
    reopen(b);
    CHECK_FALSE(w.has_system("a"));
    CHECK(w.has_system("b"));
}

TEST_CASE("agent calls: a system can change and remove itself, and read what the board runs") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    compile_as(b, 7, kHeaders + adds("void f", b.counted) +
                         "void goes(dv::World& w) { w.remove_system(\"goes\"); }\n"
                         "void slows(dv::World& w) { if (w.how_often(\"slows\") == dv::HowOften{}) w.set_how_often(\"slows\", dv::every(7)); }\n"
                         "void adds_f(dv::World& w) { if (!w.has_system(\"f\") && w.has_system(\"test.before\") && w.author_enabled(7)) w.system(\"f\", f); }\n"
                         "dv::code_process::system(\"goes\", goes);\n"
                         "dv::code_process::system(\"slows\", slows);\n"
                         "dv::code_process::system(\"adds f\", adds_f);\n");
    steps(b, 5);
    CHECK_FALSE(w.has_system("goes"));
    CHECK(info_of(w, "slows").how_often == every(7));
    CHECK(w.has_system("f"));
    CHECK(b.count() >= 3);
    CHECK(b.notices("already runs") == 0);
}

TEST_CASE("agent calls: what a turn can't change is refused as at a snippet's top level, its author is told, and the code process goes on") {
    AgentBoard b;
    World& w = *b.world;
    const save::Saver saver(w, b.dir.path + "/saved", 1);
    w.payloads();
    w.system("train", [](World& copy) { while (wait(copy)) {} }, asynchronous);
    REQUIRE(b.attach());
    const std::string f = adds("void f", b.counted);
    const auto said = [&](const std::string& body) { return compile_as(b, 7, kHeaders + now(body)).output; };
    compile_as(b, 7, kHeaders + f);
    const std::string all = said("w.system(\"test.before\", f); w.replace_system(\"nobody\", f); w.enable_system(\"nobody\", false);"
                                 "w.set_how_often(\"nobody\", dv::every(1)); w.remove_system(\"nobody\"); w.enable_author(0, false);");
    CHECK(times(all, "a system named test.before already runs on the board: it is DaVinci's own") == 1);
    CHECK(times(all, "there is no system named nobody") == 4);
    CHECK(times(all, "agent 0 is DaVinci itself and can't be switched off") == 1);
    CHECK(b.code_process_controller->host().starts() == 1);
    for (const char* fixed : {"dv.code_process", "dv.code_process.observers", "dv.payloads", "dv.text.changed", "dv.derive", "dv.save", "dv.running"}) {
        INFO(fixed);
        REQUIRE(w.has_system(fixed));
        const std::string name = "\"" + std::string(fixed) + "\"";
        const std::string why = said("w.replace_system(" + name + ", f); w.enable_system(" + name + ", false); w.set_how_often(" + name + ", dv::every(1)); w.remove_system(" + name + ");");
        const World::SystemInfo now_is = info_of(w, fixed);
        CHECK(now_is.on);
        CHECK(now_is.how_often == HowOften{});
        CHECK(now_is.author.agent == 0);
        CHECK(times(why, "agents' code can't change system " + std::string(fixed)) == 4);
    }
    // Outside a snippet's answer it is a notice.
    compile_as(b, 7, kHeaders + top_level("system(\"asks\", [](dv::World& w) { w.enable_system(\"nobody\", false); })"));
    b.step();
    CHECK(b.notices("for agent 7: system asks: there is no system named nobody") == 1);
    CHECK(b.code_process_controller->host().starts() == 1);
}

TEST_CASE("agent calls: a component that a turn removes and then sets or adds is there after it with its new value, in a system, an observer and run-once code") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    struct Two {
        Id set, added;
    };
    const Two system{counter(b), counter(b)}, observer{counter(b), counter(b)}, run_once{counter(b), counter(b)};
    const std::string again = "void again(dv::World& w, dv::Id set, dv::Id added) {\n"
                              "    w.remove<dv::StepRate>(set);\n"
                              "    w.set(set, dv::StepRate{5});\n"
                              "    w.remove<dv::StepRate>(added);\n"
                              "    w.add<dv::StepRate>(added);\n"
                              "}\n";
    const auto call = [](const Two& t) { return "again(w, " + id_of(t.set) + ", " + id_of(t.added) + ");"; };
    compile_as(b, 7, kHeaders + kTypes + again + top_level("system(\"again\", [](dv::World& w) { " + call(system) + " })") +
                         top_level("on<calls_test::Knock>(\"again\", [](dv::World& w, dv::Id, const calls_test::Knock&) { " + call(observer) + " })") + now(call(run_once)));
    w.emit(b.counted, Knock{1});
    steps(b, 2);
    for (const Two& t : {system, observer, run_once}) {
        REQUIRE(w.has<StepRate>(t.set));
        CHECK(b.count(t.set) == 5);
        REQUIRE(w.has<StepRate>(t.added));
        CHECK(b.count(t.added) == StepRate{}.hz);
    }
}

TEST_CASE("agent calls: an event emitted in a turn is heard, as one that is sent") {
    AgentBoard b;
    std::vector<int32_t> heard;
    b.world->on<Knock>([&](World&, Id, const Knock& k) { heard.push_back(k.n); });
    REQUIRE(b.attach());
    compile_as(b, 7, std::string(kHeaders) + "namespace calls_test { struct Knock { int n; }; }\n" +
                         now("w.send(" + id_of(b.counted) + ", calls_test::Knock{1}); w.emit(" + id_of(b.counted) + ", calls_test::Knock{2});"));
    steps(b, 2);
    CHECK(heard == std::vector<int32_t>{1, 2});
}

TEST_CASE("agent calls: a lambda that captures is refused when it is compiled, with what to do instead, at the top level and in a turn") {
    AgentBoard b;
    REQUIRE(b.attach());
    const std::string lambda = "[n](dv::World& w) { w.write<dv::StepRate>(" + id_of(b.counted) + ")->hz += n; }";
    const Names calls = {
        "dv::code_process::system(\"x\", " + lambda + ");",
        "dv::code_process::once(" + lambda + ");",
        "dv::code_process::replace_system(\"x\", " + lambda + ");",
        "w.system(\"x\", " + lambda + ");",
        "w.system_after(\"test.before\", \"x\", " + lambda + ", dv::every(1));",
        "w.replace_system(\"x\", " + lambda + ");",
        "dv::code_process::on<dv::StepRate>(\"x\", [n](dv::World&, dv::Id, const dv::StepRate& r) { if (r.hz == n) dv::code_process::print(\"same\"); });",
        "w.on_add<dv::StepRate>(\"x\", [n](dv::World& w, dv::Id id) { w.write<dv::StepRate>(id)->hz += n; });",
    };
    // Reads the headers once for all the refused ones.
    compile_as(b, 7, kHeaders + top_level("print(\"read\")"));
    for (const std::string& call : calls) {
        INFO(call);
        const CompileResult r = b.compile(kHeaders + ("void add(dv::World& w) { float n = 2; " + call + " }\n"));
        CHECK_FALSE(r.ok);
        CHECK(r.diagnostics.find("a system or an observer is a plain function") != std::string::npos);
        CHECK(r.diagnostics.find("keep the value in a component") != std::string::npos);
    }
    const CompileResult by_value = b.compile(std::string(kHeaders) + "void add(dv::World& w) { w.on_set<dv::StepRate>(\"x\", [](dv::World&, dv::Id, dv::StepRate) {}); }\n");
    CHECK_FALSE(by_value.ok);
    CHECK(by_value.diagnostics.find("(World&, Id, const T&)") != std::string::npos);
    REQUIRE(b.attach());
    compile_as(b, 7, system_snippet("x", b.counted, "r->hz += 1;"));
    b.step();
    CHECK(b.count() >= 1);
}

TEST_CASE("agent calls: observers added in a turn, and observers and a system of one entity, run on over a fresh code process and a restart until a turn removes them") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    const Id door = w.create(b.root), window = w.create(b.root);
    const Id heard = counter(b), added = counter(b), changed = counter(b), last = counter(b), its = counter(b), ran = counter(b), top = counter(b);
    const std::string knock = "(dv::World& w, dv::Id, const calls_test::Knock& k) ", hinge = "(dv::World& w, dv::Id, const calls_test::Hinge& h) ";
    compile_as(b, 7, kHeaders + kTypes + "void on_knock" + knock + plus(heard, "k.n") + "static void on_its_knock" + knock + plus(its, "k.n") +
                         "dv::code_process::on<calls_test::Knock>(\"top\", []" + knock + plus(top, "k.n") + ");\n" +
                         now("w.on<calls_test::Knock>(\"heard\", on_knock);\n"
                             "w.on<calls_test::Knock>(" + id_of(door) + ", \"its\", on_its_knock);\n"
                             "w.on_add<calls_test::Hinge>(\"added\", [](dv::World& w, dv::Id) " + plus(added, "1") + ");\n"
                             "w.on_set<calls_test::Hinge>(\"changed\", []" + hinge + plus(changed, "h.angle") + ");\n"
                             "w.on_remove<calls_test::Hinge>(\"last\", []" + hinge + plus(last, "h.angle") + ");\n"
                             "w.system(" + id_of(door) + ", \"runs\", [](dv::World& w, dv::Id e) { if (e == " + id_of(door) + ") " + plus(ran, "1") + "});"));
    b.step();
    const auto hears = [&](const std::vector<float>& expected) {
        const std::vector<Id> all{heard, top, its, added, changed, last, ran};
        std::vector<float> was, more;
        for (const Id e : all) was.push_back(b.count(e));
        w.emit(door, Knock{2});
        w.emit(window, Knock{3});
        w.set(window, Hinge{4});
        b.step();
        w.remove<Hinge>(window);
        b.step();
        for (size_t i = 0; i < all.size(); ++i) more.push_back(b.count(all[i]) - was[i]);
        CHECK(more == expected);
    };
    const std::vector<float> everything{5, 5, 2, 1, 4, 4, 2}, nothing(7, 0.0f);
    hears(everything);
    reload(b);
    hears(everything);
    reopen(b);
    hears(everything);
    CHECK(b.notices("no longer loads") == 0);

    const std::string seen = compile_as(b, 8, kHeaders + now("if (w.has_observer(\"heard\") && w.has_observer(\"dv.parent_gone\") && !w.has_observer(\"nobody\")) dv::code_process::print(\"seen\");")).output;
    CHECK(seen == "seen");
    const std::string removed = compile_as(b, 8, kHeaders + now("for (const char* name : {\"heard\", \"top\", \"its\", \"added\", \"changed\", \"last\", \"nobody\"}) w.remove_observer(name);"
                                                                "w.remove_system(\"runs\");")).output;
    b.step();
    CHECK(times(removed, "there is no observer named nobody to remove") == 1);
    hears(nothing);
    reload(b);
    hears(nothing);
    reopen(b);
    hears(nothing);
}

TEST_CASE("agent calls: an observer added in a turn takes the place of the one with its name; one without a name, or of an entity that isn't there, is refused with a notice") {
    AgentBoard b;
    REQUIRE(b.attach());
    const Id gone = b.world->create(b.root);
    b.world->destroy(gone);
    const std::string adds = "[](dv::World& w, dv::Id, const calls_test::Knock& k) ";
    const std::string said = compile_as(b, 7, kHeaders + kTypes + now("w.on<calls_test::Knock>(\"x\", " + adds + plus(b.counted, "k.n") + ");"
                                             "w.on<calls_test::Knock>(\"x\", " + adds + plus(b.counted, "10 * k.n") + ");"
                                             "w.on<calls_test::Knock>(" + adds + plus(b.counted, "100 * k.n") + ");"
                                             "w.on<calls_test::Knock>(" + id_of(gone) + ", \"y\", " + adds + plus(b.counted, "1000 * k.n") + ");")).output;
    CHECK(times(said, "an observer of agents' code needs a name") == 1);
    CHECK(times(said, "observer y: its entity is not on the board") == 1);
    CHECK(times(said, "observer x") == 0);
    b.world->emit(b.counted, Knock{1});
    b.step();
    CHECK(b.count() == 10);
}

TEST_CASE("agent calls: what happens while a board that opens again is still loading its agents' code reaches its observers once, when that is there") {
    AgentBoard b;
    REQUIRE(b.attach());
    compile_as(b, 7, kHeaders + kTypes + top_level("on<calls_test::Knock>(\"hears\", [](dv::World& w, dv::Id, const calls_test::Knock& k) " + plus(b.counted, "k.n") + ")"));
    b.code_process_controller.reset();
    b.open();
    for (const int32_t n : {1, 10, 100}) {
        REQUIRE_FALSE(b.code_process_controller->host().attached());
        b.world->emit(b.counted, Knock{n});
        b.step();
    }
    CHECK(b.count() == 0);
    REQUIRE(b.attach());
    steps(b, 3);
    CHECK(b.count() == 111);
}

TEST_CASE("agent calls: an observer's name stays with the agent that has it, also after a restart when another agent's earlier snippet had it before") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    const Id knocked = w.create(b.root), first = counter(b), second = counter(b), gone = counter(b);
    const auto hears = [&](const std::string& of, const std::string& name, Id counts) {
        return top_level("on<calls_test::Knock>(" + of + "\"" + name + "\", [](dv::World& w, dv::Id, const calls_test::Knock&) " + plus(counts, "1") + ")");
    };
    const std::string of_the_entity = kHeaders + kTypes + hears(id_of(knocked) + ", ", "x", first);
    const auto knock = [&] {
        w.emit(knocked, Knock{1});
        b.step();
    };
    compile_as(b, 7, of_the_entity);
    compile_as(b, 7, kHeaders + kTypes + hears(id_of(knocked) + ", ", "went with it", gone));
    knock();
    CHECK(b.count(first) == 1);
    w.destroy(knocked);
    b.step();
    compile_as(b, 8, kHeaders + kTypes + hears("", "x", second));
    REQUIRE(w.create_with_id(knocked, b.root));
    compile_as(b, 7, of_the_entity);
    CHECK(b.notices("for agent 7: an observer named x already runs on the board: it is agent 8's") == 1);
    knock();
    reload(b);
    knock();
    reopen(b);
    knock();
    CHECK(b.count(first) == 1);
    CHECK(b.count(second) == 3);
    CHECK(b.count(gone) == 1);
}

TEST_CASE("agent calls: a name of DaVinci's own is refused for an agent's observer as for its system, and for an observer also while DaVinci's is stopped") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    const std::string observer = "on<dv::ParentGone>(\"dv.parent_gone\", [](dv::World&, dv::Id, const dv::ParentGone&) {})", system = "system(\"dv.lifetime\", [](dv::World&) {})";
    const auto refused = [&](const std::string& said, const std::string& named) {
        CHECK(times(said, named) == 1);
        CHECK(times(said, "DaVinci's own") == 1);
        CHECK(times(said, "not added") == 1);
    };
    refused(compile_as(b, 7, kHeaders + now("w." + system + ";")).output, "a system named dv.lifetime");
    refused(compile_as(b, 7, kHeaders + now("w." + observer + ";")).output, "an observer named dv.parent_gone");
    compile_as(b, 7, kHeaders + top_level(observer));
    CHECK(b.notices("for agent 7: an observer named dv.parent_gone") == 1);
    compile_as(b, 7, kHeaders + now("w.remove_observer(\"dv.parent_gone\");"));
    refused(compile_as(b, 7, kHeaders + now("w." + observer + ";")).output, "an observer named dv.parent_gone");
    CHECK(b.code_process_controller->observers().empty());
    CHECK_FALSE(w.has_observer("dv.parent_gone"));
}

namespace {

// Agents' code that says what isn't as it should be.
const std::string kCheck = "void check(const char* what, bool right) { if (!right) dv::code_process::print(std::string(\"wrong: \") + what + \"\\n\"); }\n";

} // namespace

TEST_CASE("agent calls: every call of the ECS page works on the World a turn is given") {
    AgentBoard b;
    b.world->set(b.root, Placement{});
    REQUIRE(b.attach());
    const std::string types = "struct Velocity { float x, y; };\nstruct Ball { float r = 5; int n = 3; };\nstruct Tap { int n; };\n"
                              "struct Made { dv::Id ball, box, twin, gone; };\n";
    const std::string source = std::string(kHeaders) + "#include \"davinci/lib/order.hpp\"\n" + types + kCheck +
        "dv::Id board = " + id_of(b.root) + ", notes = " + id_of(b.counted) + ";\n" + R"cpp(
void bounce(dv::World& w) { if (auto v = w.try_write<Velocity>(w.get<Made>(notes)->ball)) v->x += 1; }
void shadow(dv::World&) {}
void pop(dv::World& w, dv::Id id, const Tap& t) { if (auto v = w.try_write<Velocity>(id)) v->y += t.n; }
dv::code_process::on<Tap>("pop", pop);

dv::code_process::once([](dv::World& w) {
    Made m;
    m.ball = w.create(board);
    w.set(m.ball, dv::Placement{});
    w.set(m.ball, Velocity{0, 2});
    m.twin = w.copy(m.ball);
    m.box = w.create(board);
    w.add<Ball>(m.box);
    m.gone = w.create(board);
    w.set(m.gone, Velocity{});
    w.set(notes, m);
    // What a turn makes is there to read from the next turn on.
    check("alive in its own turn", !w.alive(m.ball) && !w.get<Made>(notes));
});
)cpp";
    CHECK(compile_as(b, 7, source).output == "");
    CHECK(compile_as(b, 7, std::string(kHeaders) + R"cpp(
dv::code_process::once([](dv::World& w) {
    const Made m = *w.get<Made>(notes);
    check("create, set, get", w.alive(m.ball) && w.parent(m.ball) == board && w.get<Velocity>(m.ball)->y == 2);
    check("copy keeps the parent", w.parent(m.twin) == board && w.get<Velocity>(m.twin)->y == 2);
    check("add starts from the type's defaults", w.get<Ball>(m.box)->r == 5 && w.get<Ball>(m.box)->n == 3);
    check("has", w.has<Velocity>(m.ball) && !w.has<Velocity>(m.box));
    check("single", w.single<Ball>() == m.box && !w.single<Velocity>() && !w.single<Tap>());
    check("try_write", !w.try_write<Velocity>(m.box) && !w.try_write<Velocity>(dv::Id()));
    int seen = 0;
    w.query<Velocity, const dv::Placement>().each([&](dv::Id, Velocity& v, const dv::Placement&) { v.y = 7; ++seen; });
    check("query", seen == 2);
    const std::string text = describe(w, m.ball);
    check("describe", text.find("Placement{pos 0 0 0") != std::string::npos && text.find("Velocity{x 0, y 7}") != std::string::npos);
    w.set_parent(m.ball, m.box);
    w.remove<Velocity>(m.twin);
    w.destroy(m.gone);
    w.system("bounce", bounce);
    w.system_after("bounce", "shadow", shadow);
    w.send(m.ball, Tap{100});
});
)cpp").output == "");
    b.step();
    CHECK(info_of(*b.world, "bounce").author.agent == 7);
    CHECK(info_of(*b.world, "shadow").author.agent == 7);
    CHECK(compile_as(b, 7, std::string(kHeaders) + R"cpp(
dv::code_process::once([](dv::World& w) {
    const Made m = *w.get<Made>(notes);
    check("set_parent", w.parent(m.ball) == m.box);
    check("remove", !w.has<Velocity>(m.twin));
    check("destroy", !w.alive(m.gone) && describe(w, m.gone).find("{") == std::string::npos);
    check("send", w.get<Velocity>(m.ball)->y == 107);
    check("system", w.get<Velocity>(m.ball)->x >= 1);
    check("step_seconds", w.step_seconds() > 0);
    w.enable_system("bounce", false);
    w.remove_system("shadow");
});
)cpp").output == "");
    CHECK_FALSE(info_of(*b.world, "bounce").on);
    CHECK_FALSE(b.world->has_system("shadow"));
    CHECK(b.code_process_controller->host().starts() == 1);
}

TEST_CASE("agent calls: a ball that is erased while a game moves it doesn't stop the game") {
    AgentBoard b;
    REQUIRE(b.attach());
    const Id ball = counter(b), score = counter(b);
    compile_as(b, 7, kHeaders + ("void game(dv::World& w) { if (auto p = w.try_write<dv::StepRate>(" + id_of(ball) + ")) p->hz += 1; w.write<dv::StepRate>(" + id_of(score) +
                                 ")->hz += 1; }\ndv::code_process::system(\"game\", game);\n"));
    steps(b, 5);
    CHECK(b.count(ball) >= 5);
    b.world->destroy(ball);
    const float was = b.count(score);
    steps(b, 5);
    CHECK(b.count(score) == was + 5);
    CHECK(b.code_process_controller->host().starts() == 1);
}

TEST_CASE("agent calls: step_seconds is the board's measured time since its last step, in every turn of the step") {
    AgentBoard b;
    REQUIRE(b.attach());
    compile_as(b, 7, call_snippet("system", "time", b.counted, "r->hz = float(w.step_seconds());"));
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    b.step();
    CHECK(b.count() >= 0.06f);
    CHECK(b.count() == float(b.world->step_seconds()));
}

TEST_CASE("agent calls: with two iPads' boards there is no single one") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    const auto single = [&] {
        compile_as(b, 7, std::string(kHeaders) + "#include \"davinci/lib/machines.hpp\"\n" +
                             now("w.write<dv::StepRate>(" + id_of(b.counted) + ")->hz = float(w.single<dv::machines::Board>().v);"));
        return b.count();
    };
    const Id first = w.create();
    w.add<machines::Board>(first);
    CHECK(single() == float(first.v));
    const Id second = w.create();
    w.add<machines::Board>(second);
    CHECK(single() == 0);
}

TEST_CASE("agent calls: world_placement_now gives where an entity is once this turn has moved its parent") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    const Id arm = w.create(b.root, Placement{{10, 0, 0}}), lens = w.create(arm, Placement{{5, 0, 0}});
    b.step();
    const std::string seen = compile_as(b, 7, std::string(kHeaders) + "#include \"davinci/lib/board.hpp\"\n" +
                                                  now("const dv::Id lens = " + id_of(lens) + ";\n"
                                                      "w.write<dv::Placement>(w.parent(lens))->pos.x = 100;\n"
                                                      "dv::code_process::print(std::to_string(int(w.get<dv::WorldPlacement>(lens)->pos.x)) + \" then \" +\n"
                                                      "    std::to_string(int(dv::board::world_placement_now(w, lens)->pos.x)));"))
                                 .output;
    CHECK(seen == "15 then 105");
    CHECK(w.get<WorldPlacement>(lens)->pos.x == 105);
}

TEST_CASE("agent calls: an observer on Bounds hears how big a text has become") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    const std::vector<std::byte> font = read_asset("fonts/InterVariable.ttf");
    const Id words = text::create(w, "hello", text::add_font(w, font.data(), font.size()), text::Style{}, Placement{}, b.root);
    steps(b, 3);
    const std::string headers = std::string(kHeaders) + "#include \"davinci/lib/text.hpp\"\n";
    compile_as(b, 7, headers + now("w.on_set<dv::Bounds>(" + id_of(words) + ", \"lays out\", [](dv::World& w, dv::Id, const dv::Bounds& now) { w.write<dv::StepRate>(" +
                                   id_of(b.counted) + ")->hz = now.max.x; });"));
    steps(b, 3);
    CHECK(b.count() == 0);
    const float before = w.get<Bounds>(words)->max.x;
    compile_as(b, 7, headers + now("dv::text::set_text(w, " + id_of(words) + ", \"hello from the board\");"));
    REQUIRE(b.step_until([&] { return b.count() > 0; }));
    CHECK(b.count() > before);
    CHECK(b.count() == w.get<text::Text>(words)->extent.x);
}

TEST_CASE("agent calls: to_front, to_back and place_above order an entity among its siblings, also in the turn that makes it; children gives them in order") {
    AgentBoard b;
    World& w = *b.world;
    REQUIRE(b.attach());
    const Id list = w.create(b.root);
    w.set(list, Placement{});
    std::vector<Id> cards;
    for (int i = 0; i < 4; ++i) {
        cards.push_back(w.create(list));
        w.set(cards.back(), Placement{});
        b.step();
    }
    const auto order = [&] {
        std::vector<Id> out;
        for (const order::Entry& e : *b.library->order().children(list)) out.push_back(e.id);
        return out;
    };
    const auto card = [&](int i) { return id_of(cards[size_t(i)]); };
    const std::string headers = std::string(kHeaders) + "#include \"davinci/lib/order.hpp\"\n";
    REQUIRE(order() == cards);
    compile_as(b, 7, headers + now("dv::order::to_front(w, " + card(0) + "); dv::order::to_back(w, " + card(3) + ");"));
    b.step();
    CHECK(order() == std::vector<Id>{cards[3], cards[1], cards[2], cards[0]});
    compile_as(b, 7, headers + now("dv::order::place_above(w, " + card(0) + ", " + card(1) + ");"));
    b.step();
    CHECK(order() == std::vector<Id>{cards[3], cards[1], cards[0], cards[2]});

    const std::string seen = compile_as(b, 7, headers + now("dv::order::children(w, " + id_of(list) + ", [](dv::Id row) { dv::code_process::print(std::to_string(row.v) + \" \"); });")).output;
    std::string expected;
    for (const Id id : order()) expected += std::to_string(id.v) + " ";
    CHECK(seen == expected);

    // New ones go on top in the order they are made, and move from there.
    compile_as(b, 7, headers + "dv::Id card(dv::World& w) { dv::Id e = w.create(" + id_of(list) + "); w.set(e, dv::Placement{}); return e; }\n" +
                         now("dv::Id x = card(w), y = card(w), z = card(w); dv::order::to_back(w, z); dv::order::place_above(w, x, y);"));
    b.step();
    const std::vector<Id> all = order();
    REQUIRE(all.size() == 7);
    std::vector<Id> made;
    for (const Id id : all)
        if (std::find(cards.begin(), cards.end(), id) == cards.end()) made.push_back(id);
    std::vector<Id> by_age = made;
    std::sort(by_age.begin(), by_age.end());
    CHECK(made == std::vector<Id>{by_age[2], by_age[1], by_age[0]});
    CHECK(all.front() == by_age[2]);
    CHECK(all.back() == by_age[0]);

    // One that has no place is told.
    const Id bare = w.create(list);
    CHECK(compile_as(b, 7, headers + now("dv::order::to_front(w, " + id_of(bare) + ");")).output.find("has no Placement") != std::string::npos);
}
