// What agents' code puts into the trees of iPads is compiled once more with it, to WebAssembly.
#include <doctest/doctest.h>

#include <cstring>
#include <string>
#include <vector>

#include "two_processes.hpp"

using namespace test;

namespace {

using Strings = std::vector<std::string>;

constexpr const char* kHeaders = "#include \"compiler/api.hpp\"\n#include \"davinci/framework.hpp\"\n#include \"davinci/lib/routing.hpp\"\n";
constexpr const char* kFalls = "struct Falls { float speed = 0; };\n";
constexpr const char* kFall = "static void fall(dv::World& w) { w.query<dv::Placement, Falls>().each([](dv::Id, dv::Placement& p, Falls& f) { p.pos.y -= f.speed; }); }\n";

// Code of the main node that does this with an iPad's tree.
std::string on_main_node(const std::string& calls) { return "test::system(\"put\", [](dv::World& w) {\n    const dv::Machine ipad{dv::Id(7)};\n" + calls + "});\n"; }
const std::string kPut = on_main_node("    w.system(ipad, \"fall\", fall);\n");

bool is_webassembly(const std::vector<std::byte>& module) { return module.size() > 8 && !std::memcmp(module.data(), "\0asm", 4); }

Strings components(const Code& code) {
    Strings names;
    for (const dv::TypeDesc& d : code.ipad.components) names.push_back(d.name);
    return names;
}

Strings names(const Code& code) {
    Strings names;
    for (const IPadSystem& s : code.ipad.systems) names.push_back(s.name);
    return names;
}

Code compiled(Compiler& compiler, const std::string& source, const std::vector<Component>& on_board = {}) {
    const Compiled c = compiler.compile(source, on_board);
    REQUIRE_MESSAGE(c.ok, c.diagnostics);
    return c.code;
}

} // namespace

TEST_CASE("for an iPad: what code puts into a machine's tree is in its WebAssembly by name, with the components of agents' code that it uses; other code has none") {
    const std::unique_ptr<Compiler> compiler = open_compiler();
    const std::string defined = std::string(kHeaders) + kFalls + "struct Lamp { bool on = false; };\nstruct Unused { int n = 0; };\n" + kFall;
    const Code code = compiled(*compiler, defined + on_main_node("    w.system(ipad, \"fall\", fall);\n"
                                                                 "    w.on<dv::input::Tap>(ipad, \"toggle\", [](dv::World& w, dv::Id tapped, const dv::input::Tap&) {\n"
                                                                 "        if (auto lamp = w.try_write<Lamp>(tapped)) lamp->on = !lamp->on;\n"
                                                                 "    });\n"));
    CHECK(names(code) == Strings{"fall", "toggle"});
    CHECK(components(code) == Strings{"Falls", "Lamp"});
    CHECK(is_webassembly(code.ipad.module));
    Code back;
    REQUIRE(decode(encode(code), back));
    CHECK(names(back) == names(code));
    CHECK(back.ipad.module == code.ipad.module);
    CHECK(components(back) == components(code));

    const Code by_function = compiled(*compiler, defined + "static void give(dv::World& w, dv::Machine ipad) {\n"
                                                           "    w.system(ipad, \"fall\", fall);\n"
                                                           "    for (const auto& s : w.systems(ipad))\n"
                                                           "        if (s.on && !s.how_often.seconds) w.set_how_often(ipad, s.name, dv::every(2));\n"
                                                           "    w.enable_system(ipad, \"fall\", true);\n"
                                                           "    w.remove_system(ipad, \"dv.lifetime\");\n"
                                                           "    if (!w.system(ipad, \"dv.lifetime\")) w.remove_system(ipad, \"fall\");\n"
                                                           "}\n" + on_main_node("    give(w, ipad);\n"));
    CHECK(names(by_function) == Strings{"fall"});
    CHECK(components(by_function) == Strings{"Falls"});

    const Code other = compiled(*compiler, defined + "test::system(\"here\", fall);\n");
    CHECK(names(other).empty());
    CHECK(other.ipad.module.empty());
}

TEST_CASE("for an iPad: code can use what earlier snippets define, and is compiled again when a component it uses gets another field") {
    const std::unique_ptr<Compiler> compiler = open_compiler();
    const Code falls = compiled(*compiler, "#define SIDES 4\nnamespace shapes { constexpr float kLarge = 9; }\n" + std::string(kFalls));
    REQUIRE(compiler->started(true) == "");
    REQUIRE(compiler->compile(std::string(kHeaders) + kFall + "static float times(float a) { return a * SIDES * shapes::kLarge; }\n").ok);
    REQUIRE(compiler->started(true) == "");
    const Code put = compiled(*compiler, std::string(kHeaders) + on_main_node("    w.system(ipad, \"fall\", fall);\n"
                                                                              "    w.system(ipad, \"faster\", [](dv::World& w) {\n"
                                                                              "        w.query<Falls>().each([](dv::Id, Falls& f) { f.speed += times(shapes::kLarge); });\n"
                                                                              "    });\n"));
    REQUIRE(compiler->started(true) == "");
    CHECK(names(put) == Strings{"fall", "faster"});
    CHECK(components(put) == Strings{"Falls"});
    CHECK(is_webassembly(put.ipad.module));

    compiled(*compiler, "struct Falls { float speed = 0; float bounce = 0.5f; };\n", {{"Falls", dv::layout_hash(falls.records.front().desc)}});
    const std::vector<uint32_t> ids = {put.id};
    const Again again = compiler->again(ids);
    REQUIRE(again.unfit.empty());
    const Code* now = nullptr;
    for (const Code& c : again.codes)
        if (c.id == put.id) now = &c;
    REQUIRE(now);
    CHECK(names(*now) == names(put));
    CHECK(now->ipad.module != put.ipad.module);
    REQUIRE(now->ipad.components.size() == 1);
    CHECK(now->ipad.components.front().fields.size() == 2);
}

TEST_CASE("for an iPad: code that takes queries goes there, a function and a lambda") {
    const std::unique_ptr<Compiler> compiler = open_compiler();
    const Code code = compiled(*compiler, std::string(kHeaders) + kFalls + "struct Lamp { bool on = false; };\n" +
                                              "static void fall(dv::Query<dv::Placement, const Falls> q) { q.each([](dv::Id, dv::Placement& p, const Falls& f) { p.pos.y -= f.speed; }); }\n" +
                                              on_main_node("    w.system(ipad, \"fall\", fall);\n"
                                                           "    w.system(ipad, \"lamps\", [](dv::Query<const Falls> q, dv::Commands& c) {\n"
                                                           "        q.each([&](dv::Id id, const Falls&) { c.set(id, Lamp{true}); });\n"
                                                           "    });\n"));
    CHECK(names(code) == Strings{"fall", "lamps"});
    CHECK(components(code) == Strings{"Falls", "Lamp"});
    CHECK(is_webassembly(code.ipad.module));
}

TEST_CASE("for an iPad: a function and a lambda in a namespace of the agent's own go there") {
    const std::unique_ptr<Compiler> compiler = open_compiler();
    const Code code = compiled(*compiler, std::string(kHeaders) + "namespace game {\n" + kFalls + "namespace {\n" + kFall + "}\n" +
                                              "static void give(dv::World& w, dv::Machine ipad) {\n"
                                              "    w.system(ipad, \"fall\", fall);\n"
                                              "    w.system(ipad, \"faster\", [](dv::World& w) { w.query<Falls>().each([](dv::Id, Falls& f) { f.speed += 1; }); });\n"
                                              "}\n}\n" + on_main_node("    game::give(w, ipad);\n"));
    CHECK(names(code) == Strings{"fall", "faster"});
    CHECK(components(code).size() == 1);
    CHECK(is_webassembly(code.ipad.module));
}

TEST_CASE("for an iPad: code that can't go there is refused, with the reason and the place") {
    const std::unique_ptr<Compiler> compiler = open_compiler();
    const auto refused = [&](const std::string& source, const Strings& said) {
        const Compiled c = compiler->compile(kHeaders + source);
        CHECK_FALSE(c.ok);
        for (const std::string& each : said) CHECK_MESSAGE(c.diagnostics.find(each) != std::string::npos, c.diagnostics);
    };
    refused(std::string(kFalls) + kFall + "void put(dv::World& w, const char* name) {\n    w.system(dv::Machine{dv::Id(7)}, name, fall);\n}\n", {"snippet-", ":7:", "string literal"});
    refused(std::string(kFalls) + kFall + on_main_node("    w.system(ipad, \"fall\", fall);\n    w.replace_system(ipad, \"fall\", [](dv::World&) {});\n"), {":9:", "by the same name"});
    refused("static void put(dv::World& w, void (*code)(dv::World&)) {\n    w.system(dv::Machine{dv::Id(7)}, \"some\", code);\n}\n", {"snippet-", ":5:", "a function by its name"});
    refused("static void put(dv::World& w, dv::Machine ipad) {\n    constexpr float kFast = 2;\n    w.system(ipad, \"fast\", [](dv::World& w) {\n"
            "        w.query<dv::Placement>().each([](dv::Id, dv::Placement& p) { p.pos.y -= kFast; });\n    });\n}\n",
            {"for an iPad", "a lambda can't use what the function around it declares", "kFast", "snippet-", ":7:"});
    refused("static void stop(dv::World& w) {\n    w.remove_system(\"fall\");\n}\n" + on_main_node("    w.system(ipad, \"stop\", stop);\n"), {"for an iPad", "remove_system", "snippet-", ":5:"});
    refused("struct Count { long n = 0; };\nstatic void count(dv::World& w) { w.query<Count>().each([](dv::Id, Count& c) { ++c.n; }); }\n" + on_main_node("    w.system(ipad, \"count\", count);\n"),
            {"for an iPad", "Count", "int64_t"});
}
